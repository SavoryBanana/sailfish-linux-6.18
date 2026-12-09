// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm QSEECOM (/dev/qseecom) userspace compatibility driver for mainline Linux 6.18
 *
 * Bridges stock Android/Qualcomm libQSEEComAPI.so & qseecomd ioctls onto
 * mainline qcom_scm (QSEE 4.0 ARM64 SMC) with physically contiguous DMA
 * bounce buffers and full TrustZone listener callback support.
 */

#define pr_fmt(fmt) "qseecom_compat: " fmt

#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/fs.h>
#include <linux/ioctl.h>
#include <linux/iosys-map.h>
#include <linux/list.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

/* QSEE 4.0 SMC owners / services / commands */
#define TZ_OWNER_SIP				2
#define TZ_OWNER_TZ_APPS			48
#define TZ_OWNER_QSEE_OS			50

#define TZ_SVC_APP_ID_PLACEHOLDER		0
#define TZ_SVC_APP_MGR				1
#define TZ_SVC_LISTENER				2
#define TZ_SVC_EXTERNAL				3
#define TZ_SVC_INFO				6

#define TZ_OS_APP_START_ID			0x01
#define TZ_OS_APP_SHUTDOWN_ID			0x02
#define TZ_OS_APP_LOOKUP_ID			0x03
#define TZ_OS_APP_REGION_NOTIFICATION_ID	0x05
#define TZ_OS_LOAD_SERVICES_IMAGE_ID		0x07
#define TZ_OS_UNLOAD_SERVICES_IMAGE_ID		0x08

#define TZ_OS_REGISTER_LISTENER_ID		0x01
#define TZ_OS_DEREGISTER_LISTENER_ID		0x02
#define TZ_OS_LISTENER_RESPONSE_HANDLER_ID	0x03

#define TZ_OS_LOAD_EXTERNAL_IMAGE_ID		0x01
#define TZ_OS_UNLOAD_EXTERNAL_IMAGE_ID		0x02

#define TZ_APP_QSAPP_SEND_DATA_ID		0x01
#define TZ_INFO_GET_FEATURE_VERSION_ID		0x03

#define QSEE_RESULT_SUCCESS			0
#define QSEE_RESULT_INCOMPLETE			1
#define QSEE_RESULT_BLOCKED_ON_LISTENER		2
#define QSEE_RESULT_FAILURE			0xFFFFFFFFULL

#define QSEE_RESP_TYPE_APP_ID			0xEE01ULL
#define QSEE_RESP_TYPE_LISTENER_ID		0xEE02ULL

/* SCM arginfo encoding matching qcom_scm.h */
#define SCM_VAL		0
#define SCM_RO		1
#define SCM_RW		2
#define SCM_ARGS_0()				(0U)
#define SCM_ARGS_1(a)				(1U | ((a) << 4))
#define SCM_ARGS_2(a, b)			(2U | ((a) << 4) | ((b) << 6))
#define SCM_ARGS_3(a, b, c)			(3U | ((a) << 4) | ((b) << 6) | ((c) << 8))
#define SCM_ARGS_5(a, b, c, d, e)		(5U | ((a) << 4) | ((b) << 6) | ((c) << 8) | \
						 ((d) << 10) | ((e) << 12))

/* UAPI structs matching MSM8996 Android include/uapi/linux/qseecom.h */
#define QSEECOM_IOC_MAGIC			0x97
#define MAX_ION_FD				4
#define MAX_APP_NAME_SIZE			64

struct qseecom_register_listener_req {
	uint32_t listener_id;
	int32_t ifd_data_fd;
	void __user *virt_sb_base;
	uint32_t sb_size;
};

struct qseecom_send_cmd_req {
	void __user *cmd_req_buf;
	unsigned int cmd_req_len;
	void __user *resp_buf;
	unsigned int resp_len;
};

struct qseecom_ion_fd_info {
	int32_t fd;
	uint32_t cmd_buf_offset;
};

struct qseecom_send_modfd_cmd_req {
	void __user *cmd_req_buf;
	unsigned int cmd_req_len;
	void __user *resp_buf;
	unsigned int resp_len;
	struct qseecom_ion_fd_info ifd_data[MAX_ION_FD];
};

struct qseecom_send_modfd_listener_resp {
	void __user *resp_buf_ptr;
	unsigned int resp_len;
	struct qseecom_ion_fd_info ifd_data[MAX_ION_FD];
};

struct qseecom_load_img_req {
	uint32_t mdt_len;
	uint32_t img_len;
	int32_t ifd_data_fd;
	char img_name[MAX_APP_NAME_SIZE];
	uint32_t app_arch;
	uint32_t app_id;
};

struct qseecom_set_sb_mem_param_req {
	int32_t ifd_data_fd;
	void __user *virt_sb_base;
	uint32_t sb_len;
};

struct qseecom_qseos_version_req {
	unsigned int qseos_version;
};

struct qseecom_qseos_app_load_query {
	char app_name[MAX_APP_NAME_SIZE];
	uint32_t app_id;
	uint32_t app_arch;
};

#define QSEECOM_IOCTL_REGISTER_LISTENER_REQ \
	_IOWR(QSEECOM_IOC_MAGIC, 1, struct qseecom_register_listener_req)
#define QSEECOM_IOCTL_UNREGISTER_LISTENER_REQ \
	_IO(QSEECOM_IOC_MAGIC, 2)
#define QSEECOM_IOCTL_SEND_CMD_REQ \
	_IOWR(QSEECOM_IOC_MAGIC, 3, struct qseecom_send_cmd_req)
#define QSEECOM_IOCTL_SEND_MODFD_CMD_REQ \
	_IOWR(QSEECOM_IOC_MAGIC, 4, struct qseecom_send_modfd_cmd_req)
#define QSEECOM_IOCTL_RECEIVE_REQ \
	_IO(QSEECOM_IOC_MAGIC, 5)
#define QSEECOM_IOCTL_SEND_RESP_REQ \
	_IO(QSEECOM_IOC_MAGIC, 6)
#define QSEECOM_IOCTL_LOAD_APP_REQ \
	_IOWR(QSEECOM_IOC_MAGIC, 7, struct qseecom_load_img_req)
#define QSEECOM_IOCTL_SET_MEM_PARAM_REQ \
	_IOWR(QSEECOM_IOC_MAGIC, 8, struct qseecom_set_sb_mem_param_req)
#define QSEECOM_IOCTL_UNLOAD_APP_REQ \
	_IO(QSEECOM_IOC_MAGIC, 9)
#define QSEECOM_IOCTL_GET_QSEOS_VERSION_REQ \
	_IOWR(QSEECOM_IOC_MAGIC, 10, struct qseecom_qseos_version_req)
#define QSEECOM_IOCTL_PERF_ENABLE_REQ \
	_IO(QSEECOM_IOC_MAGIC, 11)
#define QSEECOM_IOCTL_PERF_DISABLE_REQ \
	_IO(QSEECOM_IOC_MAGIC, 12)
#define QSEECOM_IOCTL_LOAD_EXTERNAL_ELF_REQ \
	_IOWR(QSEECOM_IOC_MAGIC, 13, struct qseecom_load_img_req)
#define QSEECOM_IOCTL_UNLOAD_EXTERNAL_ELF_REQ \
	_IO(QSEECOM_IOC_MAGIC, 14)
#define QSEECOM_IOCTL_APP_LOADED_QUERY_REQ \
	_IOWR(QSEECOM_IOC_MAGIC, 15, struct qseecom_qseos_app_load_query)
#define QSEECOM_IOCTL_SEND_MODFD_RESP \
	_IOWR(QSEECOM_IOC_MAGIC, 21, struct qseecom_send_modfd_listener_resp)
#define QSEECOM_IOCTL_SET_BUS_SCALING_REQ \
	_IOWR(QSEECOM_IOC_MAGIC, 22, int)
#define QSEECOM_IOCTL_SEND_MODFD_CMD_64_REQ \
	_IOWR(QSEECOM_IOC_MAGIC, 35, struct qseecom_send_modfd_cmd_req)
#define QSEECOM_IOCTL_SEND_MODFD_RESP_64 \
	_IOWR(QSEECOM_IOC_MAGIC, 36, struct qseecom_send_modfd_listener_resp)

#define DEFAULT_SECAPP_REGION_PA	0x86600000ULL
#define DEFAULT_SECAPP_REGION_SIZE	0x02200000ULL

struct qseecom_listener_entry {
	struct list_head list;
	uint32_t id;
	struct dma_buf *dmabuf;
	struct iosys_map map;
	void *tz_va;
	dma_addr_t tz_pa;
	size_t sb_len;
	wait_queue_head_t rcv_wq;
	wait_queue_head_t resp_wq;
	bool rcv_pending;
	bool resp_ready;
	bool unregistered;
	int resp_status;
};

struct qseecom_app_entry {
	struct list_head list;
	char name[MAX_APP_NAME_SIZE];
	uint32_t app_id;
	int refcnt;
};

struct qseecom_client {
	struct mutex lock;
	bool is_listener;
	struct qseecom_listener_entry *listener;

	/* Client shared buffer (SET_MEM_PARAM_REQ) */
	struct dma_buf *sb_dmabuf;
	struct iosys_map sb_map;
	unsigned long virt_sb_base;
	void *tz_va;
	dma_addr_t tz_pa;
	size_t sb_len;

	/* Loaded app state */
	uint32_t app_id;
	bool app_loaded;
	bool ext_elf_loaded;
};

struct qseecom_modfd_bounce {
	struct dma_buf *dmabuf;
	struct iosys_map map;
	void *tz_va;
	dma_addr_t tz_pa;
	size_t len;
};

static struct device *g_qsee_dev;
static u32 g_qsee_version;
static DEFINE_MUTEX(g_app_lock);
static LIST_HEAD(g_app_list);
static DEFINE_MUTEX(g_listener_lock);
static LIST_HEAD(g_listener_list);
static DEFINE_MUTEX(g_tz_cmd_lock);

static struct qseecom_listener_entry *find_listener_locked(uint32_t id)
{
	struct qseecom_listener_entry *e;

	list_for_each_entry(e, &g_listener_list, list) {
		if (e->id == id)
			return e;
	}
	return NULL;
}

static struct qseecom_app_entry *find_app_by_name_locked(const char *name)
{
	struct qseecom_app_entry *a;

	list_for_each_entry(a, &g_app_list, list) {
		if (strncmp(a->name, name, MAX_APP_NAME_SIZE) == 0)
			return a;
	}
	return NULL;
}

static struct qseecom_app_entry *find_app_by_id_locked(uint32_t app_id)
{
	struct qseecom_app_entry *a;

	list_for_each_entry(a, &g_app_list, list) {
		if (a->app_id == app_id)
			return a;
	}
	return NULL;
}

/*
 * Issue a QSEE SMC and service any BLOCKED_ON_LISTENER / INCOMPLETE responses
 * synchronously until TZ returns SUCCESS or FAILURE.
 */
static int qseecom_scm_call_with_listeners(u32 owner, u32 svc, u32 cmd,
					   u32 arginfo, const u64 args[10],
					   u64 res[3])
{
	int ret;

	int loops = 0;

	ret = qcom_scm_qseecom_raw_call(owner, svc, cmd, arginfo, args, res);
	if (ret) {
		pr_warn("scm(%u,%u,%u) failed ret=%d a0=0x%llx a1=0x%llx a2=0x%llx a3=0x%llx\n",
			owner, svc, cmd, ret, args[0], args[1], args[2], args[3]);
		return ret;
	}

	while (res[0] == QSEE_RESULT_BLOCKED_ON_LISTENER ||
	       res[0] == QSEE_RESULT_INCOMPLETE) {
		if (++loops > 64) {
			pr_err("scm(%u,%u,%u) listener loop limit exceeded res=0x%llx/0x%llx/0x%llx\n",
			       owner, svc, cmd, res[0], res[1], res[2]);
			return -ETIMEDOUT;
		}
		if (res[1] != QSEE_RESP_TYPE_LISTENER_ID) {
			pr_warn("scm(%u,%u,%u) incomplete non-listener res=0x%llx/0x%llx/0x%llx\n",
				owner, svc, cmd, res[0], res[1], res[2]);
			return -EIO;
		}

		/* Dispatch listener request (res[0] == INCOMPLETE or BLOCKED_ON_LISTENER,
		 * res[1] == QSEE_RESP_TYPE_LISTENER_ID, res[2] == listener_id) */
		uint32_t lid = (uint32_t)res[2];
		struct qseecom_listener_entry *l;
		u64 resp_args[10] = { 0 };
		int lstatus = -1;

		mutex_lock(&g_listener_lock);
		l = find_listener_locked(lid);
		if (l && !l->unregistered) {
			/* Copy TZ request from coherent bounce buffer to user ION buffer */
			memcpy(l->map.vaddr, l->tz_va, l->sb_len);
			l->resp_ready = false;
			l->rcv_pending = true;
			wake_up_interruptible(&l->rcv_wq);
		} else {
			l = NULL;
		}
		mutex_unlock(&g_listener_lock);

		if (!l) {
			pr_warn("TZ requested unregistered listener 0x%x\n", lid);
			resp_args[0] = lid;
			resp_args[1] = (u64)(-1);
		} else {
			long w = wait_event_interruptible_timeout(
				l->resp_wq, l->resp_ready || l->unregistered,
				msecs_to_jiffies(10000));
			if (w <= 0 || l->unregistered) {
				pr_warn("listener 0x%x response timeout/cancelled\n", lid);
				lstatus = -1;
			} else {
				memcpy(l->tz_va, l->map.vaddr, l->sb_len);
				lstatus = l->resp_status;
			}
			resp_args[0] = lid;
			resp_args[1] = (u64)(s64)lstatus;
		}

		ret = qcom_scm_qseecom_raw_call(TZ_OWNER_QSEE_OS,
						TZ_SVC_LISTENER,
						TZ_OS_LISTENER_RESPONSE_HANDLER_ID,
						SCM_ARGS_2(SCM_VAL, SCM_VAL),
						resp_args, res);
		if (ret) {
			pr_warn("listener 0x%x resp scm failed ret=%d lstatus=%d\n",
				lid, ret, lstatus);
			return ret;
		}
	}

	return 0;
}

static int qseecom_lookup_app_tz(const char *app_name, uint32_t *out_app_id)
{
	void *va;
	dma_addr_t pa;
	size_t len = strnlen(app_name, MAX_APP_NAME_SIZE - 1);
	u64 args[10] = { 0 };
	u64 res[3] = { 0 };
	int ret;

	va = dma_alloc_coherent(g_qsee_dev, PAGE_SIZE, &pa, GFP_KERNEL);
	if (!va)
		return -ENOMEM;

	memset(va, 0, PAGE_SIZE);
	memcpy(va, app_name, len);

	args[0] = pa;
	args[1] = len;

	mutex_lock(&g_tz_cmd_lock);
	ret = qseecom_scm_call_with_listeners(TZ_OWNER_QSEE_OS,
					      TZ_SVC_APP_MGR,
					      TZ_OS_APP_LOOKUP_ID,
					      SCM_ARGS_2(SCM_RW, SCM_VAL),
					      args, res);
	mutex_unlock(&g_tz_cmd_lock);

	dma_free_coherent(g_qsee_dev, PAGE_SIZE, va, pa);

	if (ret)
		return ret;
	if (res[0] != QSEE_RESULT_SUCCESS || res[1] != QSEE_RESP_TYPE_APP_ID)
		return -ENOENT;

	*out_app_id = (uint32_t)res[2];
	return 0;
}

static int qseecom_ioctl_set_mem_param(struct qseecom_client *c, void __user *argp)
{
	struct qseecom_set_sb_mem_param_req req;
	struct dma_buf *dmabuf;
	struct iosys_map map;
	void *tz_va;
	dma_addr_t tz_pa;
	size_t alloc_len;
	int ret;

	if (copy_from_user(&req, argp, sizeof(req)))
		return -EFAULT;

	if (req.ifd_data_fd < 0 || req.sb_len == 0 || req.sb_len > (16U * 1024U * 1024U))
		return -EINVAL;

	dmabuf = dma_buf_get(req.ifd_data_fd);
	if (IS_ERR(dmabuf))
		return PTR_ERR(dmabuf);

	ret = dma_buf_vmap_unlocked(dmabuf, &map);
	if (ret) {
		dma_buf_put(dmabuf);
		return ret;
	}

	alloc_len = PAGE_ALIGN(req.sb_len);
	tz_va = dma_alloc_coherent(g_qsee_dev, alloc_len, &tz_pa, GFP_KERNEL);
	if (!tz_va) {
		dma_buf_vunmap_unlocked(dmabuf, &map);
		dma_buf_put(dmabuf);
		return -ENOMEM;
	}

	mutex_lock(&c->lock);
	if (c->tz_va) {
		dma_free_coherent(g_qsee_dev, PAGE_ALIGN(c->sb_len), c->tz_va, c->tz_pa);
		dma_buf_vunmap_unlocked(c->sb_dmabuf, &c->sb_map);
		dma_buf_put(c->sb_dmabuf);
	}
	c->sb_dmabuf = dmabuf;
	c->sb_map = map;
	c->virt_sb_base = (unsigned long)req.virt_sb_base;
	c->tz_va = tz_va;
	c->tz_pa = tz_pa;
	c->sb_len = req.sb_len;
	mutex_unlock(&c->lock);

	return 0;
}

static int qseecom_ioctl_register_listener(struct qseecom_client *c, void __user *argp)
{
	struct qseecom_register_listener_req req;
	struct qseecom_listener_entry *l;
	struct dma_buf *dmabuf;
	struct iosys_map map;
	void *tz_va;
	dma_addr_t tz_pa;
	u64 args[10] = { 0 };
	u64 res[3] = { 0 };
	int ret;

	if (copy_from_user(&req, argp, sizeof(req)))
		return -EFAULT;

	if (req.ifd_data_fd < 0 || req.sb_size == 0 || req.sb_size > (8U * 1024U * 1024U))
		return -EINVAL;

	dmabuf = dma_buf_get(req.ifd_data_fd);
	if (IS_ERR(dmabuf))
		return PTR_ERR(dmabuf);

	ret = dma_buf_vmap_unlocked(dmabuf, &map);
	if (ret) {
		dma_buf_put(dmabuf);
		return ret;
	}

	tz_va = dma_alloc_coherent(g_qsee_dev, PAGE_ALIGN(req.sb_size), &tz_pa, GFP_KERNEL);
	if (!tz_va) {
		dma_buf_vunmap_unlocked(dmabuf, &map);
		dma_buf_put(dmabuf);
		return -ENOMEM;
	}

	l = kzalloc(sizeof(*l), GFP_KERNEL);
	if (!l) {
		dma_free_coherent(g_qsee_dev, PAGE_ALIGN(req.sb_size), tz_va, tz_pa);
		dma_buf_vunmap_unlocked(dmabuf, &map);
		dma_buf_put(dmabuf);
		return -ENOMEM;
	}

	l->id = req.listener_id;
	l->dmabuf = dmabuf;
	l->map = map;
	l->tz_va = tz_va;
	l->tz_pa = tz_pa;
	l->sb_len = req.sb_size;
	init_waitqueue_head(&l->rcv_wq);
	init_waitqueue_head(&l->resp_wq);

	args[0] = req.listener_id;
	args[1] = tz_pa;
	args[2] = req.sb_size;

	mutex_lock(&g_tz_cmd_lock);
	ret = qcom_scm_qseecom_raw_call(TZ_OWNER_QSEE_OS,
					TZ_SVC_LISTENER,
					TZ_OS_REGISTER_LISTENER_ID,
					SCM_ARGS_3(SCM_VAL, SCM_RW, SCM_VAL),
					args, res);
	mutex_unlock(&g_tz_cmd_lock);

	if (ret || res[0] != QSEE_RESULT_SUCCESS) {
		pr_err("register listener 0x%x failed ret=%d res=0x%llx\n",
		       req.listener_id, ret, res[0]);
		kfree(l);
		dma_free_coherent(g_qsee_dev, PAGE_ALIGN(req.sb_size), tz_va, tz_pa);
		dma_buf_vunmap_unlocked(dmabuf, &map);
		dma_buf_put(dmabuf);
		return ret ? ret : -EIO;
	}

	mutex_lock(&g_listener_lock);
	list_add_tail(&l->list, &g_listener_list);
	mutex_unlock(&g_listener_lock);

	mutex_lock(&c->lock);
	c->is_listener = true;
	c->listener = l;
	mutex_unlock(&c->lock);

	pr_info("registered listener 0x%x (sb=%u bytes, pa=%pad)\n",
		req.listener_id, req.sb_size, &tz_pa);
	return 0;
}

static int qseecom_unregister_listener(struct qseecom_client *c)
{
	struct qseecom_listener_entry *l;
	u64 args[10] = { 0 };
	u64 res[3] = { 0 };

	mutex_lock(&c->lock);
	l = c->listener;
	c->listener = NULL;
	c->is_listener = false;
	mutex_unlock(&c->lock);

	if (!l)
		return 0;

	mutex_lock(&g_listener_lock);
	l->unregistered = true;
	list_del_init(&l->list);
	wake_up_interruptible(&l->rcv_wq);
	wake_up_interruptible(&l->resp_wq);
	mutex_unlock(&g_listener_lock);

	args[0] = l->id;
	mutex_lock(&g_tz_cmd_lock);
	qcom_scm_qseecom_raw_call(TZ_OWNER_QSEE_OS,
				  TZ_SVC_LISTENER,
				  TZ_OS_DEREGISTER_LISTENER_ID,
				  SCM_ARGS_1(SCM_VAL),
				  args, res);
	mutex_unlock(&g_tz_cmd_lock);

	dma_free_coherent(g_qsee_dev, PAGE_ALIGN(l->sb_len), l->tz_va, l->tz_pa);
	dma_buf_vunmap_unlocked(l->dmabuf, &l->map);
	dma_buf_put(l->dmabuf);
	kfree(l);
	return 0;
}

static int qseecom_ioctl_load_app(struct qseecom_client *c, void __user *argp)
{
	struct qseecom_load_img_req req;
	struct qseecom_app_entry *app;
	uint32_t app_id = 0;
	int ret;

	if (copy_from_user(&req, argp, sizeof(req)))
		return -EFAULT;

	req.img_name[MAX_APP_NAME_SIZE - 1] = '\0';

	/* First check if already tracked locally or already loaded in TZ */
	mutex_lock(&g_app_lock);
	app = find_app_by_name_locked(req.img_name);
	if (app) {
		app->refcnt++;
		app_id = app->app_id;
		mutex_unlock(&g_app_lock);
		goto done;
	}
	mutex_unlock(&g_app_lock);

	if (qseecom_lookup_app_tz(req.img_name, &app_id) == 0) {
		app = kzalloc(sizeof(*app), GFP_KERNEL);
		if (app) {
			strscpy(app->name, req.img_name, sizeof(app->name));
			app->app_id = app_id;
			app->refcnt = 1;
			mutex_lock(&g_app_lock);
			list_add_tail(&app->list, &g_app_list);
			mutex_unlock(&g_app_lock);
		}
		pr_info("found already-loaded TZ app '%s' (id=0x%x)\n", req.img_name, app_id);
		goto done;
	}

	/* Load ELF image from dmabuf via physically contiguous bounce buffer */
	if (req.ifd_data_fd < 0 || req.img_len == 0 || req.img_len > (16U * 1024U * 1024U))
		return -EINVAL;

	{
		struct dma_buf *dmabuf;
		struct iosys_map map;
		void *img_va;
		dma_addr_t img_pa;
		size_t alloc_len = PAGE_ALIGN(req.img_len);
		u64 args[10] = { 0 };
		u64 res[3] = { 0 };

		dmabuf = dma_buf_get(req.ifd_data_fd);
		if (IS_ERR(dmabuf))
			return PTR_ERR(dmabuf);

		ret = dma_buf_vmap_unlocked(dmabuf, &map);
		if (ret) {
			dma_buf_put(dmabuf);
			return ret;
		}

		img_va = dma_alloc_coherent(g_qsee_dev, alloc_len, &img_pa, GFP_KERNEL);
		if (!img_va) {
			dma_buf_vunmap_unlocked(dmabuf, &map);
			dma_buf_put(dmabuf);
			return -ENOMEM;
		}

		memcpy(img_va, map.vaddr, req.img_len);
		dma_buf_vunmap_unlocked(dmabuf, &map);
		dma_buf_put(dmabuf);

		args[0] = req.mdt_len;
		args[1] = req.img_len;
		args[2] = img_pa;

		mutex_lock(&g_tz_cmd_lock);
		ret = qseecom_scm_call_with_listeners(TZ_OWNER_QSEE_OS,
						      TZ_SVC_APP_MGR,
						      TZ_OS_APP_START_ID,
						      SCM_ARGS_3(SCM_VAL, SCM_VAL, SCM_VAL),
						      args, res);
		mutex_unlock(&g_tz_cmd_lock);

		dma_free_coherent(g_qsee_dev, alloc_len, img_va, img_pa);

		if (ret || res[0] != QSEE_RESULT_SUCCESS) {
			pr_err("LOAD_APP '%s' failed ret=%d res=0x%llx type=0x%llx data=0x%llx\n",
			       req.img_name, ret, res[0], res[1], res[2]);
			return ret ? ret : -EIO;
		}
		app_id = (uint32_t)res[2];
	}

	app = kzalloc(sizeof(*app), GFP_KERNEL);
	if (app) {
		strscpy(app->name, req.img_name, sizeof(app->name));
		app->app_id = app_id;
		app->refcnt = 1;
		mutex_lock(&g_app_lock);
		list_add_tail(&app->list, &g_app_list);
		mutex_unlock(&g_app_lock);
	}
	pr_info("loaded TZ app '%s' (id=0x%x)\n", req.img_name, app_id);

done:
	mutex_lock(&c->lock);
	c->app_id = app_id;
	c->app_loaded = true;
	mutex_unlock(&c->lock);

	req.app_id = app_id;
	if (copy_to_user(argp, &req, sizeof(req)))
		return -EFAULT;
	return 0;
}

static int qseecom_unload_app(struct qseecom_client *c)
{
	uint32_t app_id;
	bool do_shutdown = false;
	struct qseecom_app_entry *app;

	mutex_lock(&c->lock);
	if (!c->app_loaded) {
		mutex_unlock(&c->lock);
		return 0;
	}
	app_id = c->app_id;
	c->app_loaded = false;
	c->app_id = 0;
	mutex_unlock(&c->lock);

	mutex_lock(&g_app_lock);
	app = find_app_by_id_locked(app_id);
	if (app) {
		if (--app->refcnt <= 0) {
			list_del(&app->list);
			kfree(app);
			do_shutdown = true;
		}
	}
	mutex_unlock(&g_app_lock);

	if (do_shutdown) {
		u64 args[10] = { app_id };
		u64 res[3] = { 0 };

		mutex_lock(&g_tz_cmd_lock);
		qseecom_scm_call_with_listeners(TZ_OWNER_QSEE_OS,
						TZ_SVC_APP_MGR,
						TZ_OS_APP_SHUTDOWN_ID,
						SCM_ARGS_1(SCM_VAL),
						args, res);
		mutex_unlock(&g_tz_cmd_lock);
	}
	return 0;
}

static int qseecom_ioctl_load_ext_elf(struct qseecom_client *c, void __user *argp)
{
	struct qseecom_load_img_req req;
	struct dma_buf *dmabuf;
	struct iosys_map map;
	void *img_va;
	dma_addr_t img_pa;
	size_t alloc_len;
	u64 args[10] = { 0 };
	u64 res[3] = { 0 };
	int ret;

	if (copy_from_user(&req, argp, sizeof(req)))
		return -EFAULT;

	if (req.ifd_data_fd < 0 || req.img_len == 0 || req.img_len > (16U * 1024U * 1024U))
		return -EINVAL;

	dmabuf = dma_buf_get(req.ifd_data_fd);
	if (IS_ERR(dmabuf))
		return PTR_ERR(dmabuf);

	ret = dma_buf_vmap_unlocked(dmabuf, &map);
	if (ret) {
		dma_buf_put(dmabuf);
		return ret;
	}

	alloc_len = PAGE_ALIGN(req.img_len);
	img_va = dma_alloc_coherent(g_qsee_dev, alloc_len, &img_pa, GFP_KERNEL);
	if (!img_va) {
		dma_buf_vunmap_unlocked(dmabuf, &map);
		dma_buf_put(dmabuf);
		return -ENOMEM;
	}

	memcpy(img_va, map.vaddr, req.img_len);
	dma_buf_vunmap_unlocked(dmabuf, &map);
	dma_buf_put(dmabuf);

	args[0] = req.mdt_len;
	args[1] = req.img_len;
	args[2] = img_pa;

	mutex_lock(&g_tz_cmd_lock);
	ret = qseecom_scm_call_with_listeners(TZ_OWNER_QSEE_OS,
					      TZ_SVC_APP_MGR,
					      TZ_OS_LOAD_SERVICES_IMAGE_ID,
					      SCM_ARGS_3(SCM_VAL, SCM_VAL, SCM_VAL),
					      args, res);
	if (ret || res[0] != QSEE_RESULT_SUCCESS) {
		memset(res, 0, sizeof(res));
		ret = qseecom_scm_call_with_listeners(TZ_OWNER_QSEE_OS,
						      TZ_SVC_EXTERNAL,
						      TZ_OS_LOAD_EXTERNAL_IMAGE_ID,
						      SCM_ARGS_3(SCM_VAL, SCM_VAL, SCM_VAL),
						      args, res);
	}
	mutex_unlock(&g_tz_cmd_lock);

	dma_free_coherent(g_qsee_dev, alloc_len, img_va, img_pa);

	if (ret || res[0] != QSEE_RESULT_SUCCESS) {
		pr_err("LOAD_EXTERNAL_ELF '%s' failed ret=%d res=0x%llx\n",
		       req.img_name, ret, res[0]);
		return ret ? ret : -EIO;
	}

	mutex_lock(&c->lock);
	c->ext_elf_loaded = true;
	mutex_unlock(&c->lock);

	pr_info("loaded TZ common/services ELF '%s'\n", req.img_name);
	return 0;
}

static int qseecom_send_cmd_common(struct qseecom_client *c,
				   void __user *cmd_req_buf, unsigned int cmd_req_len,
				   void __user *resp_buf, unsigned int resp_len,
				   const struct qseecom_ion_fd_info *ifd_data,
				   bool is_64)
{
	struct qseecom_modfd_bounce bounces[MAX_ION_FD] = {};
	size_t req_off = 0, rsp_off = 0;
	bool use_user_copy = false;
	u64 args[10] = { 0 };
	u64 res[3] = { 0 };
	int i, ret = 0;

	mutex_lock(&c->lock);
	if (!c->app_loaded || !c->tz_va || c->sb_len == 0) {
		pr_warn("send_cmd EINVAL#1: loaded=%d tz_va=%p sb_len=%zu\n",
			c->app_loaded, c->tz_va, c->sb_len);
		mutex_unlock(&c->lock);
		return -EINVAL;
	}

	if (cmd_req_len > c->sb_len || resp_len > c->sb_len) {
		pr_warn("send_cmd EINVAL#2: req_len=0x%x rsp_len=0x%x sb_len=0x%zx\n",
			cmd_req_len, resp_len, c->sb_len);
		mutex_unlock(&c->lock);
		return -EINVAL;
	}

	/* Compute offsets inside client shared buffer */
	if (c->virt_sb_base &&
	    (unsigned long)cmd_req_buf >= c->virt_sb_base &&
	    (unsigned long)cmd_req_buf + cmd_req_len <= c->virt_sb_base + c->sb_len &&
	    (unsigned long)resp_buf >= c->virt_sb_base &&
	    (unsigned long)resp_buf < c->virt_sb_base + c->sb_len) {
		req_off = (unsigned long)cmd_req_buf - c->virt_sb_base;
		rsp_off = (unsigned long)resp_buf - c->virt_sb_base;
		if (rsp_off + resp_len > c->sb_len)
			resp_len = c->sb_len - rsp_off;
		memcpy((u8 *)c->tz_va + req_off, (u8 *)c->sb_map.vaddr + req_off, cmd_req_len);
		if (rsp_off >= req_off + cmd_req_len)
			memset((u8 *)c->tz_va + rsp_off, 0, resp_len);
	} else {
		if ((size_t)cmd_req_len + resp_len > c->sb_len) {
			pr_warn("send_cmd EINVAL#3: virt=0x%lx req=%p+0x%x rsp=%p+0x%x sb=0x%zx\n",
				c->virt_sb_base, cmd_req_buf, cmd_req_len,
				resp_buf, resp_len, c->sb_len);
			mutex_unlock(&c->lock);
			return -EINVAL;
		}
		use_user_copy = true;
		req_off = 0;
		rsp_off = cmd_req_len;
		if (copy_from_user(c->tz_va, cmd_req_buf, cmd_req_len)) {
			mutex_unlock(&c->lock);
			return -EFAULT;
		}
	}

	/* Prepare bounce buffers for any MODFD ION/DMA-BUF handles */
	if (ifd_data) {
		for (i = 0; i < MAX_ION_FD; i++) {
			struct dma_buf *db;
			size_t b_len;

			if (ifd_data[i].fd <= 0)
				continue;

			db = dma_buf_get(ifd_data[i].fd);
			if (IS_ERR(db)) {
				ret = PTR_ERR(db);
				goto cleanup_bounces;
			}
			b_len = db->size;
			if (b_len == 0 || b_len > (16U * 1024U * 1024U)) {
				dma_buf_put(db);
				ret = -EINVAL;
				goto cleanup_bounces;
			}
			ret = dma_buf_vmap_unlocked(db, &bounces[i].map);
			if (ret) {
				dma_buf_put(db);
				goto cleanup_bounces;
			}
			bounces[i].tz_va = dma_alloc_coherent(g_qsee_dev, PAGE_ALIGN(b_len),
							      &bounces[i].tz_pa, GFP_KERNEL);
			if (!bounces[i].tz_va) {
				dma_buf_vunmap_unlocked(db, &bounces[i].map);
				dma_buf_put(db);
				ret = -ENOMEM;
				goto cleanup_bounces;
			}
			bounces[i].dmabuf = db;
			bounces[i].len = b_len;
			memcpy(bounces[i].tz_va, bounces[i].map.vaddr, b_len);

			if (is_64) {
				if (ifd_data[i].cmd_buf_offset + sizeof(u64) <= cmd_req_len) {
					u64 pa64 = (u64)bounces[i].tz_pa;

					memcpy((u8 *)c->tz_va + req_off + ifd_data[i].cmd_buf_offset,
					       &pa64, sizeof(pa64));
				}
			} else {
				if (ifd_data[i].cmd_buf_offset + sizeof(u32) <= cmd_req_len) {
					u32 pa32 = (u32)bounces[i].tz_pa;

					memcpy((u8 *)c->tz_va + req_off + ifd_data[i].cmd_buf_offset,
					       &pa32, sizeof(pa32));
				}
			}
		}
	}

	args[0] = c->app_id;
	args[1] = c->tz_pa + req_off;
	args[2] = cmd_req_len;
	args[3] = c->tz_pa + rsp_off;
	args[4] = resp_len;

	mutex_lock(&g_tz_cmd_lock);
	ret = qseecom_scm_call_with_listeners(TZ_OWNER_TZ_APPS,
					      TZ_SVC_APP_ID_PLACEHOLDER,
					      TZ_APP_QSAPP_SEND_DATA_ID,
					      SCM_ARGS_5(SCM_VAL, SCM_RW, SCM_VAL, SCM_RW, SCM_VAL),
					      args, res);
	mutex_unlock(&g_tz_cmd_lock);

	if (ret == 0 && res[0] == QSEE_RESULT_SUCCESS) {
		if (use_user_copy) {
			if (copy_to_user(resp_buf, (u8 *)c->tz_va + rsp_off, resp_len))
				ret = -EFAULT;
		} else {
			memcpy((u8 *)c->sb_map.vaddr + rsp_off, (u8 *)c->tz_va + rsp_off, resp_len);
		}
	} else if (ret == 0) {
		pr_warn("send_cmd app=0x%x TZ failure res=0x%llx/0x%llx/0x%llx req_len=0x%x rsp_len=0x%x\n",
			c->app_id, res[0], res[1], res[2], cmd_req_len, resp_len);
		ret = -EIO;
	}

cleanup_bounces:
	for (i = 0; i < MAX_ION_FD; i++) {
		if (!bounces[i].dmabuf)
			continue;
		if (ret == 0)
			memcpy(bounces[i].map.vaddr, bounces[i].tz_va, bounces[i].len);
		dma_free_coherent(g_qsee_dev, PAGE_ALIGN(bounces[i].len),
				  bounces[i].tz_va, bounces[i].tz_pa);
		dma_buf_vunmap_unlocked(bounces[i].dmabuf, &bounces[i].map);
		dma_buf_put(bounces[i].dmabuf);
	}
	mutex_unlock(&c->lock);
	return ret;
}

static long qseecom_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct qseecom_client *c = file->private_data;
	void __user *argp = (void __user *)arg;

	switch (cmd) {
	case QSEECOM_IOCTL_GET_QSEOS_VERSION_REQ: {
		/* Downstream qseecom returns QSEOS_VERSION_14 (0x14), NOT the raw
		 * QSEE firmware version (0x1001000). libQSEEComAPI's QSEECom_receive_req()
		 * checks handle->qseos_version == 0x14 before copying the ION shared
		 * buffer into stack-backed listener buffers (e.g. libdrmfs fs_start 0xa). */
		struct qseecom_qseos_version_req req = { .qseos_version = 0x14 };

		if (copy_to_user(argp, &req, sizeof(req)))
			return -EFAULT;
		return 0;
	}
	case QSEECOM_IOCTL_SET_MEM_PARAM_REQ:
		return qseecom_ioctl_set_mem_param(c, argp);

	case QSEECOM_IOCTL_REGISTER_LISTENER_REQ:
		return qseecom_ioctl_register_listener(c, argp);

	case QSEECOM_IOCTL_UNREGISTER_LISTENER_REQ:
		return qseecom_unregister_listener(c);

	case QSEECOM_IOCTL_RECEIVE_REQ: {
		struct qseecom_listener_entry *l = c->listener;
		int ret;

		if (!l)
			return -EINVAL;
		ret = wait_event_interruptible(l->rcv_wq, l->rcv_pending || l->unregistered);
		if (ret)
			return ret;
		if (l->unregistered)
			return -EINVAL;
		l->rcv_pending = false;
		return 0;
	}
	case QSEECOM_IOCTL_SEND_RESP_REQ:
	case QSEECOM_IOCTL_SEND_MODFD_RESP:
	case QSEECOM_IOCTL_SEND_MODFD_RESP_64: {
		struct qseecom_listener_entry *l = c->listener;

		if (!l)
			return -EINVAL;
		l->resp_status = 0;
		l->resp_ready = true;
		wake_up_interruptible(&l->resp_wq);
		return 0;
	}
	case QSEECOM_IOCTL_LOAD_APP_REQ:
		return qseecom_ioctl_load_app(c, argp);

	case QSEECOM_IOCTL_UNLOAD_APP_REQ:
		return qseecom_unload_app(c);

	case QSEECOM_IOCTL_LOAD_EXTERNAL_ELF_REQ:
		return qseecom_ioctl_load_ext_elf(c, argp);

	case QSEECOM_IOCTL_UNLOAD_EXTERNAL_ELF_REQ:
		return 0;

	case QSEECOM_IOCTL_APP_LOADED_QUERY_REQ: {
		struct qseecom_qseos_app_load_query q;
		uint32_t app_id = 0;
		int ret;

		if (copy_from_user(&q, argp, sizeof(q)))
			return -EFAULT;
		q.app_name[MAX_APP_NAME_SIZE - 1] = '\0';
		ret = qseecom_lookup_app_tz(q.app_name, &app_id);
		if (ret == 0) {
			struct qseecom_app_entry *app;

			mutex_lock(&g_app_lock);
			app = find_app_by_id_locked(app_id);
			if (app) {
				app->refcnt++;
			} else {
				/* Preloaded by bootloader (e.g. keymaster): start refcnt at 2 so
				 * temporary clients closing it don't shut down the TZ app. */
				app = kzalloc(sizeof(*app), GFP_KERNEL);
				if (app) {
					strscpy(app->name, q.app_name, sizeof(app->name));
					app->app_id = app_id;
					app->refcnt = 2;
					list_add_tail(&app->list, &g_app_list);
				}
			}
			mutex_unlock(&g_app_lock);

			mutex_lock(&c->lock);
			c->app_id = app_id;
			c->app_loaded = true;
			mutex_unlock(&c->lock);

			q.app_id = app_id;
			if (copy_to_user(argp, &q, sizeof(q)))
				return -EFAULT;
			return -EEXIST;
		}
		if (ret == -ENOENT) {
			q.app_id = 0;
			if (copy_to_user(argp, &q, sizeof(q)))
				return -EFAULT;
			return 0;
		}
		return ret;
	}
	case QSEECOM_IOCTL_SEND_CMD_REQ: {
		struct qseecom_send_cmd_req req;

		if (copy_from_user(&req, argp, sizeof(req)))
			return -EFAULT;
		return qseecom_send_cmd_common(c, req.cmd_req_buf, req.cmd_req_len,
					       req.resp_buf, req.resp_len, NULL, false);
	}
	case QSEECOM_IOCTL_SEND_MODFD_CMD_REQ:
	case QSEECOM_IOCTL_SEND_MODFD_CMD_64_REQ: {
		struct qseecom_send_modfd_cmd_req req;

		if (copy_from_user(&req, argp, sizeof(req)))
			return -EFAULT;
		return qseecom_send_cmd_common(c, req.cmd_req_buf, req.cmd_req_len,
					       req.resp_buf, req.resp_len, req.ifd_data,
					       cmd == QSEECOM_IOCTL_SEND_MODFD_CMD_64_REQ);
	}
	case QSEECOM_IOCTL_PERF_ENABLE_REQ:
	case QSEECOM_IOCTL_PERF_DISABLE_REQ:
	case QSEECOM_IOCTL_SET_BUS_SCALING_REQ:
		return 0;

	default:
		pr_warn_ratelimited("unsupported ioctl cmd=0x%x (nr=%u size=%u)\n",
				    cmd, _IOC_NR(cmd), _IOC_SIZE(cmd));
		return -ENOTTY;
	}
}

static int qseecom_open(struct inode *inode, struct file *file)
{
	struct qseecom_client *c;

	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;

	mutex_init(&c->lock);
	file->private_data = c;
	return 0;
}

static int qseecom_release(struct inode *inode, struct file *file)
{
	struct qseecom_client *c = file->private_data;

	if (!c)
		return 0;

	if (c->is_listener)
		qseecom_unregister_listener(c);
	if (c->app_loaded)
		qseecom_unload_app(c);

	mutex_lock(&c->lock);
	if (c->tz_va) {
		dma_free_coherent(g_qsee_dev, PAGE_ALIGN(c->sb_len), c->tz_va, c->tz_pa);
		dma_buf_vunmap_unlocked(c->sb_dmabuf, &c->sb_map);
		dma_buf_put(c->sb_dmabuf);
		c->tz_va = NULL;
	}
	mutex_unlock(&c->lock);

	kfree(c);
	return 0;
}

static const struct file_operations qseecom_fops = {
	.owner		= THIS_MODULE,
	.open		= qseecom_open,
	.release	= qseecom_release,
	.unlocked_ioctl	= qseecom_ioctl,
};

static struct miscdevice qseecom_misc = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "qseecom",
	.fops	= &qseecom_fops,
	.mode	= 0666,
};

static int qseecom_compat_probe(struct platform_device *pdev)
{
	struct resource *res_mem;
	u64 secapp_pa = DEFAULT_SECAPP_REGION_PA;
	u64 secapp_size = DEFAULT_SECAPP_REGION_SIZE;
	u64 args[10] = { 0 };
	u64 res[3] = { 0 };
	int ret;

	if (!qcom_scm_is_available())
		return -EPROBE_DEFER;

	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	res_mem = platform_get_resource_byname(pdev, IORESOURCE_MEM, "secapp-region");
	if (res_mem) {
		secapp_pa = res_mem->start;
		secapp_size = resource_size(res_mem);
	}

	g_qsee_dev = &pdev->dev;

	/* Query QSEE version (feature ID 10) */
	args[0] = 10;
	ret = qcom_scm_qseecom_raw_call(TZ_OWNER_SIP, TZ_SVC_INFO,
					TZ_INFO_GET_FEATURE_VERSION_ID,
					SCM_ARGS_1(SCM_VAL), args, res);
	if (ret == 0) {
		g_qsee_version = (u32)res[0];
		pr_info("QSEE version 0x%x\n", g_qsee_version);
	} else {
		g_qsee_version = 0x1000000;
		pr_warn("QSEE version query failed (%d), defaulting to 0x%x\n",
			ret, g_qsee_version);
	}

	/* Notify QSEE of the reserved secapp-region (0x86600000, 34 MiB on MSM8996) */
	memset(args, 0, sizeof(args));
	memset(res, 0, sizeof(res));
	args[0] = secapp_pa;
	args[1] = secapp_size;
	ret = qcom_scm_qseecom_raw_call(TZ_OWNER_QSEE_OS, TZ_SVC_APP_MGR,
					TZ_OS_APP_REGION_NOTIFICATION_ID,
					SCM_ARGS_2(SCM_RW, SCM_VAL), args, res);
	pr_info("APP_REGION_NOTIFICATION(0x%llx, 0x%llx) ret=%d res=0x%llx\n",
		secapp_pa, secapp_size, ret, res[0]);

	ret = misc_register(&qseecom_misc);
	if (ret) {
		pr_err("failed to register /dev/qseecom (%d)\n", ret);
		return ret;
	}

	pr_info("/dev/qseecom ready\n");
	return 0;
}

static const struct of_device_id qseecom_compat_of_match[] = {
	{ .compatible = "qcom,qseecom" },
	{ }
};
MODULE_DEVICE_TABLE(of, qseecom_compat_of_match);

static struct platform_driver qseecom_compat_driver = {
	.probe = qseecom_compat_probe,
	.driver = {
		.name = "qseecom_compat",
		.of_match_table = qseecom_compat_of_match,
	},
};

module_platform_driver(qseecom_compat_driver);

MODULE_DESCRIPTION("Qualcomm QSEECOM /dev/qseecom compatibility driver");
MODULE_LICENSE("GPL");
