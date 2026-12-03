// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal Qualcomm QDSP6 Voice (MVM/CVS/CVP) APR bridge for Google Pixel (sailfish).
 *
 * Exposes /dev/q6voice for audio_hal to start/stop cellular voice call routing
 * between the modem voice stream ("default modem voice") and the active Q6AFE
 * RX/TX ports (SLIMBUS_6_RX / QUATERNARY_MI2S_RX + SLIMBUS_0_TX).
 */

#include <linux/completion.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/soc/qcom/apr.h>
#include <linux/uaccess.h>
#include <dt-bindings/sound/qcom,q6afe.h>
#include "q6afe.h"

/* Standard Qualcomm CVD v2.x APR opcodes */
#define APRV2_IBASIC_CMD_DESTROY_SESSION		0x0001003C

#define VSS_ISTREAM_CMD_CREATE_PASSIVE_CONTROL_SESSION	0x00011140

#define VSS_IMVM_CMD_CREATE_PASSIVE_CONTROL_SESSION	0x000110FF
#define VSS_IMVM_CMD_ATTACH_STREAM			0x0001123C
#define VSS_IMVM_CMD_DETACH_STREAM			0x0001123D
#define VSS_IMVM_CMD_ATTACH_VOCPROC			0x0001123E
#define VSS_IMVM_CMD_DETACH_VOCPROC			0x0001123F
#define VSS_IMVM_CMD_START_VOICE			0x00011190
#define VSS_IMVM_CMD_STOP_VOICE				0x00011192

#define VSS_IVOCPROC_CMD_CREATE_FULL_CONTROL_SESSION	0x000100C3
#define VSS_IVOCPROC_CMD_CREATE_FULL_CONTROL_SESSION_V2	0x000112BF
#define VSS_IVOCPROC_CMD_ENABLE				0x000100C6
#define VSS_IVOCPROC_CMD_DISABLE			0x000110E1
#define VSS_IVOCPROC_CMD_SET_RX_VOLUME_INDEX		0x000110EE

#define VSS_IVOCPROC_DIRECTION_TX_AND_RX		2
#define VSS_IVOCPROC_PORT_ID_NONE			0xFFFF
#define VSS_IVOCPROC_TOPOLOGY_ID_NONE			0x00010F70
#define VSS_NETWORK_ID_DEFAULT				0x00010037
#define VSS_ICOMMON_CAL_NETWORK_ID_NONE			0x00011134
#define VSS_IVOCPROC_VOCPROC_MODE_EC_INT_MIXING		0x00010F7C

#define ADSP_EALREADY					0x00000009

#define VOICE_MMODE1_SESSION_NAME			"11C05000"
#define VOICE_SESSION_NAME				"default modem voice"

enum q6v_svc_kind {
	Q6V_SVC_MVM = 0,
	Q6V_SVC_CVS = 1,
	Q6V_SVC_CVP = 2,
	Q6V_SVC_MAX = 3,
};

struct q6v_svc {
	struct apr_device *adev;
	struct completion done;
	u32 last_opcode;
	u32 last_status;
	u16 last_handle;
};

struct vss_imvm_attach_cmd {
	u16 handle;
} __packed;

struct vss_ivocproc_create_v1_cmd {
	u16 direction;
	u16 tx_port_id;
	u32 tx_topology_id;
	u16 rx_port_id;
	u32 rx_topology_id;
	u32 network_id;
} __packed;

struct vss_ivocproc_create_v2_cmd {
	u16 direction;
	u16 tx_port_id;
	u32 tx_topology_id;
	u16 rx_port_id;
	u32 rx_topology_id;
	u32 profile_id;
	u32 vocproc_mode;
	u16 ec_ref_port_id;
} __packed;

static DEFINE_MUTEX(g_voice_lock);
static struct q6v_svc g_svcs[Q6V_SVC_MAX];
static bool g_misc_registered;
static bool g_voice_active;
static bool g_attached_stream;
static u16 g_mvm_handle;
static u16 g_cvs_handle;
static u16 g_cvp_handle;
static u16 g_active_rx_port;
static u16 g_active_tx_port;

static int q6v_send_raw(enum q6v_svc_kind kind, u8 dest_domain, u8 dest_svc,
			u16 dest_port, u32 opcode, const void *payload,
			size_t payload_len, u16 *out_handle, u32 *out_status,
			unsigned int timeout_ms)
{
	struct q6v_svc *svc = &g_svcs[kind];
	struct apr_pkt *pkt;
	size_t pkt_size = APR_HDR_SIZE + payload_len;
	int ret;

	if (!svc->adev)
		return -ENODEV;

	pkt = kzalloc(pkt_size, GFP_KERNEL);
	if (!pkt)
		return -ENOMEM;

	pkt->hdr.hdr_field = APR_SEQ_CMD_HDR_FIELD;
	pkt->hdr.pkt_size = pkt_size;
	pkt->hdr.src_port = 0;
	pkt->hdr.dest_domain = dest_domain;
	pkt->hdr.dest_svc = dest_svc;
	pkt->hdr.dest_port = dest_port;
	pkt->hdr.token = opcode;
	pkt->hdr.opcode = opcode;
	if (payload && payload_len)
		memcpy(pkt->payload, payload, payload_len);

	reinit_completion(&svc->done);
	svc->last_opcode = 0;
	svc->last_status = 0xFFFFFFFF;
	svc->last_handle = 0;

	ret = apr_send_pkt(svc->adev, pkt);
	kfree(pkt);
	if (ret < 0)
		return ret;

	if (!wait_for_completion_timeout(&svc->done, msecs_to_jiffies(timeout_ms)))
		return -ETIMEDOUT;

	if (out_status)
		*out_status = svc->last_status;
	if (svc->last_status == 0 && out_handle)
		*out_handle = svc->last_handle;
	return svc->last_status ? -EIO : 0;
}

static int q6v_send_sync(enum q6v_svc_kind kind, u16 dest_port, u32 opcode,
			 const void *payload, size_t payload_len, u16 *out_handle)
{
	u32 status = 0xFFFFFFFF;
	int ret;

	ret = q6v_send_raw(kind, 0, 0, dest_port, opcode, payload, payload_len,
			   out_handle, &status, 1000);
	if (ret == -ETIMEDOUT)
		pr_err("sailfish_q6voice: svc %d opcode 0x%08x timed out\n", kind, opcode);
	else if (ret == -EIO)
		pr_err("sailfish_q6voice: svc %d opcode 0x%08x failed status=0x%x\n",
		       kind, opcode, status);
	return ret;
}

static void q6v_stop_locked(void)
{
	if (!g_voice_active && !g_mvm_handle && !g_cvs_handle && !g_cvp_handle)
		return;

	if (g_mvm_handle) {
		(void)q6v_send_sync(Q6V_SVC_MVM, g_mvm_handle,
				    VSS_IMVM_CMD_STOP_VOICE, NULL, 0, NULL);
	}
	if (g_cvp_handle) {
		(void)q6v_send_sync(Q6V_SVC_CVP, g_cvp_handle,
				    VSS_IVOCPROC_CMD_DISABLE, NULL, 0, NULL);
	}
	if (g_mvm_handle && g_cvp_handle) {
		struct vss_imvm_attach_cmd det = { .handle = g_cvp_handle };
		(void)q6v_send_sync(Q6V_SVC_MVM, g_mvm_handle,
				    VSS_IMVM_CMD_DETACH_VOCPROC, &det, sizeof(det), NULL);
	}
	if (g_mvm_handle && g_cvs_handle && g_attached_stream) {
		struct vss_imvm_attach_cmd det = { .handle = g_cvs_handle };
		(void)q6v_send_sync(Q6V_SVC_MVM, g_mvm_handle,
				    VSS_IMVM_CMD_DETACH_STREAM, &det, sizeof(det), NULL);
	}
	g_attached_stream = false;
	if (g_cvp_handle) {
		(void)q6v_send_sync(Q6V_SVC_CVP, g_cvp_handle,
				    APRV2_IBASIC_CMD_DESTROY_SESSION, NULL, 0, NULL);
		g_cvp_handle = 0;
	}
	if (g_mvm_handle) {
		(void)q6v_send_sync(Q6V_SVC_MVM, g_mvm_handle,
				    APRV2_IBASIC_CMD_DESTROY_SESSION, NULL, 0, NULL);
		g_mvm_handle = 0;
	}
	if (g_cvs_handle) {
		(void)q6v_send_sync(Q6V_SVC_CVS, g_cvs_handle,
				    APRV2_IBASIC_CMD_DESTROY_SESSION, NULL, 0, NULL);
		g_cvs_handle = 0;
	}

	g_voice_active = false;
	g_active_rx_port = 0;
	g_active_tx_port = 0;
	pr_info("sailfish_q6voice: voice session stopped\n");
}

static int q6v_start_locked(u16 rx_port, u16 tx_port)
{
	struct vss_ivocproc_create_v2_cmd cvp_cmd;
	struct vss_imvm_attach_cmd att;
	const char *sess_name = VOICE_MMODE1_SESSION_NAME;
	size_t sess_len = sizeof(VOICE_MMODE1_SESSION_NAME);
	u16 vol_idx = 5;
	int ret;

	if (!g_svcs[Q6V_SVC_MVM].adev || !g_svcs[Q6V_SVC_CVS].adev ||
	    !g_svcs[Q6V_SVC_CVP].adev) {
		pr_err("sailfish_q6voice: APR voice services not ready (mvm=%d cvs=%d cvp=%d)\n",
		       !!g_svcs[Q6V_SVC_MVM].adev, !!g_svcs[Q6V_SVC_CVS].adev,
		       !!g_svcs[Q6V_SVC_CVP].adev);
		return -ENODEV;
	}

	if (g_voice_active && g_active_rx_port == rx_port && g_active_tx_port == tx_port)
		return 0;

	if (g_voice_active)
		q6v_stop_locked();

	/* 1. Create passive CVS session (prefer MSM8996 VoiceMMode1 "11C05000") */
	ret = q6v_send_sync(Q6V_SVC_CVS, 0, VSS_ISTREAM_CMD_CREATE_PASSIVE_CONTROL_SESSION,
			    sess_name, sess_len, &g_cvs_handle);
	if (ret) {
		sess_name = VOICE_SESSION_NAME;
		sess_len = sizeof(VOICE_SESSION_NAME);
		ret = q6v_send_sync(Q6V_SVC_CVS, 0, VSS_ISTREAM_CMD_CREATE_PASSIVE_CONTROL_SESSION,
				    sess_name, sess_len, &g_cvs_handle);
		if (ret)
			goto err;
	}

	/* 2. Create passive MVM session */
	ret = q6v_send_sync(Q6V_SVC_MVM, 0, VSS_IMVM_CMD_CREATE_PASSIVE_CONTROL_SESSION,
			    sess_name, sess_len, &g_mvm_handle);
	if (ret)
		goto err;

	/* 3. Create full-control CVP session bound to active AFE RX/TX ports */
	memset(&cvp_cmd, 0, sizeof(cvp_cmd));
	cvp_cmd.direction = VSS_IVOCPROC_DIRECTION_TX_AND_RX;
	cvp_cmd.tx_port_id = tx_port;
	cvp_cmd.tx_topology_id = VSS_IVOCPROC_TOPOLOGY_ID_NONE;
	cvp_cmd.rx_port_id = rx_port;
	cvp_cmd.rx_topology_id = VSS_IVOCPROC_TOPOLOGY_ID_NONE;
	cvp_cmd.profile_id = VSS_NETWORK_ID_DEFAULT;
	cvp_cmd.vocproc_mode = VSS_IVOCPROC_VOCPROC_MODE_EC_INT_MIXING;
	cvp_cmd.ec_ref_port_id = VSS_IVOCPROC_PORT_ID_NONE;

	ret = q6v_send_sync(Q6V_SVC_CVP, 0, VSS_IVOCPROC_CMD_CREATE_FULL_CONTROL_SESSION_V2,
			    &cvp_cmd, sizeof(cvp_cmd), &g_cvp_handle);
	if (ret) {
		struct vss_ivocproc_create_v1_cmd cvp_v1 = {
			.direction = VSS_IVOCPROC_DIRECTION_TX_AND_RX,
			.tx_port_id = tx_port,
			.tx_topology_id = VSS_IVOCPROC_TOPOLOGY_ID_NONE,
			.rx_port_id = rx_port,
			.rx_topology_id = VSS_IVOCPROC_TOPOLOGY_ID_NONE,
			.network_id = VSS_NETWORK_ID_DEFAULT,
		};
		ret = q6v_send_sync(Q6V_SVC_CVP, 0, VSS_IVOCPROC_CMD_CREATE_FULL_CONTROL_SESSION,
				    &cvp_v1, sizeof(cvp_v1), &g_cvp_handle);
	}
	if (ret)
		goto err;

	/* 4. Attach CVS stream (already attached by modem on VoiceMMode1) & CVP vocproc to MVM */
	att.handle = g_cvs_handle;
	{
		u32 st = 0xFFFFFFFF;
		ret = q6v_send_raw(Q6V_SVC_MVM, 0, 0, g_mvm_handle,
				   VSS_IMVM_CMD_ATTACH_STREAM, &att, sizeof(att),
				   NULL, &st, 1000);
		if (ret == 0) {
			g_attached_stream = true;
		} else if (st == ADSP_EALREADY) {
			g_attached_stream = false;
			ret = 0;
		} else {
			pr_err("sailfish_q6voice: ATTACH_STREAM failed r=%d status=0x%x\n", ret, st);
			goto err;
		}
	}

	att.handle = g_cvp_handle;
	ret = q6v_send_sync(Q6V_SVC_MVM, g_mvm_handle, VSS_IMVM_CMD_ATTACH_VOCPROC,
			    &att, sizeof(att), NULL);
	if (ret)
		goto err;

	/* 5. Enable CVP, set RX volume, and start MVM voice */
	ret = q6v_send_sync(Q6V_SVC_CVP, g_cvp_handle, VSS_IVOCPROC_CMD_ENABLE,
			    NULL, 0, NULL);
	if (ret)
		goto err;

	(void)q6v_send_sync(Q6V_SVC_CVP, g_cvp_handle, VSS_IVOCPROC_CMD_SET_RX_VOLUME_INDEX,
			    &vol_idx, sizeof(vol_idx), NULL);

	{
		u32 st = 0xFFFFFFFF;
		ret = q6v_send_raw(Q6V_SVC_MVM, 0, 0, g_mvm_handle,
				   VSS_IMVM_CMD_START_VOICE, NULL, 0,
				   NULL, &st, 1000);
		if (ret && st != ADSP_EALREADY) {
			pr_err("sailfish_q6voice: START_VOICE failed r=%d status=0x%x\n", ret, st);
			goto err;
		}
		ret = 0;
	}

	g_voice_active = true;
	g_active_rx_port = rx_port;
	g_active_tx_port = tx_port;
	pr_info("sailfish_q6voice: voice started (sess=%s rx=0x%04x tx=0x%04x mvm=0x%x cvs=0x%x cvp=0x%x)\n",
		sess_name, rx_port, tx_port, g_mvm_handle, g_cvs_handle, g_cvp_handle);
	return 0;

err:
	q6v_stop_locked();
	return ret;
}

static ssize_t q6v_dev_write(struct file *filp, const char __user *ubuf,
			     size_t count, loff_t *ppos)
{
	char cmd[32];
	size_t len = min(count, sizeof(cmd) - 1);
	int ret = 0;

	if (copy_from_user(cmd, ubuf, len))
		return -EFAULT;
	cmd[len] = '\0';
	strim(cmd);

	mutex_lock(&g_voice_lock);
	if (strcmp(cmd, "stop") == 0) {
		q6v_stop_locked();
	} else if (strcmp(cmd, "earpiece") == 0 || strcmp(cmd, "headphones") == 0) {
		int rx = q6afe_get_port_id(SLIMBUS_6_RX);
		int tx = q6afe_get_port_id(SLIMBUS_0_TX);
		ret = q6v_start_locked((u16)rx, (u16)tx);
	} else if (strcmp(cmd, "speaker") == 0) {
		int rx = q6afe_get_port_id(QUATERNARY_MI2S_RX);
		int tx = q6afe_get_port_id(SLIMBUS_0_TX);
		ret = q6v_start_locked((u16)rx, (u16)tx);
	} else {
		ret = -EINVAL;
	}
	mutex_unlock(&g_voice_lock);

	return ret ? ret : (ssize_t)count;
}

static const struct file_operations q6v_fops = {
	.owner = THIS_MODULE,
	.write = q6v_dev_write,
};

static struct miscdevice q6v_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "q6voice",
	.fops = &q6v_fops,
	.mode = 0666,
};

static int q6v_apr_callback(struct apr_device *adev, struct apr_resp_pkt *data)
{
	struct q6v_svc *svc = dev_get_drvdata(&adev->dev);

	if (!svc || !data)
		return 0;

	if (data->hdr.opcode == APR_BASIC_RSP_RESULT &&
	    data->payload_size >= sizeof(struct aprv2_ibasic_rsp_result_t)) {
		struct aprv2_ibasic_rsp_result_t *res = data->payload;

		svc->last_opcode = res->opcode;
		svc->last_status = res->status;
		svc->last_handle = data->hdr.src_port;
		complete(&svc->done);
	} else if (data->hdr.opcode == APR_RSP_ACCEPTED) {
		/* Intermediate ACCEPTED; wait for BASIC_RSP_RESULT */
	} else {
		pr_info("sailfish_q6voice: rx opcode 0x%08x src_domain=%u src_svc=%u src_port=0x%x len=%u\n",
			data->hdr.opcode, data->hdr.src_domain, data->hdr.src_svc,
			data->hdr.src_port, data->payload_size);
	}

	return 0;
}

static int q6v_apr_probe(struct apr_device *adev)
{
	enum q6v_svc_kind kind = (enum q6v_svc_kind)(uintptr_t)of_device_get_match_data(&adev->dev);

	if (kind >= Q6V_SVC_MAX)
		return -EINVAL;

	mutex_lock(&g_voice_lock);
	init_completion(&g_svcs[kind].done);
	g_svcs[kind].adev = adev;
	dev_set_drvdata(&adev->dev, &g_svcs[kind]);

	if (!g_misc_registered &&
	    g_svcs[Q6V_SVC_MVM].adev && g_svcs[Q6V_SVC_CVS].adev &&
	    g_svcs[Q6V_SVC_CVP].adev) {
		if (misc_register(&q6v_misc) == 0) {
			g_misc_registered = true;
			pr_info("sailfish_q6voice: MVM/CVS/CVP APR ready (domain=%u, /dev/q6voice)\n",
				adev->domain_id);
		}
	}
	mutex_unlock(&g_voice_lock);
	return 0;
}

static void q6v_apr_remove(struct apr_device *adev)
{
	enum q6v_svc_kind kind = (enum q6v_svc_kind)(uintptr_t)of_device_get_match_data(&adev->dev);

	mutex_lock(&g_voice_lock);
	q6v_stop_locked();
	if (kind < Q6V_SVC_MAX)
		g_svcs[kind].adev = NULL;
	if (g_misc_registered) {
		misc_deregister(&q6v_misc);
		g_misc_registered = false;
	}
	mutex_unlock(&g_voice_lock);
}

static const struct of_device_id q6v_of_match[] = {
	{ .compatible = "qcom,q6mvm", .data = (void *)Q6V_SVC_MVM },
	{ .compatible = "qcom,q6cvs", .data = (void *)Q6V_SVC_CVS },
	{ .compatible = "qcom,q6cvp", .data = (void *)Q6V_SVC_CVP },
	{ }
};
MODULE_DEVICE_TABLE(of, q6v_of_match);

static struct apr_driver q6v_apr_driver = {
	.probe = q6v_apr_probe,
	.remove = q6v_apr_remove,
	.callback = q6v_apr_callback,
	.driver = {
		.name = "sailfish-q6voice",
		.of_match_table = q6v_of_match,
	},
};
module_apr_driver(q6v_apr_driver);

MODULE_DESCRIPTION("Minimal QDSP6 Voice APR driver for Google Pixel (sailfish)");
MODULE_LICENSE("GPL");
