// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal NXP PN551 I2C NCI character driver (/dev/pn544) for Google Pixel (sailfish).
 *
 * Exposes raw NCI frame read/write + VEN/FWDL power control ioctl for
 * Android's AIDL INfc HAL without pulling in the kernel NFC networking stack.
 */

#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/ioctl.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#define PN544_MAGIC		0xE9
#define PN544_SET_PWR		_IOW(PN544_MAGIC, 0x01, unsigned int)
#define PN544_MAX_NCI_FRAME	260

struct sailfish_pn551 {
	struct i2c_client *client;
	struct miscdevice misc;
	struct gpio_desc *ven_gpio;
	struct gpio_desc *irq_gpio;
	struct gpio_desc *fwdl_gpio;
	int irq;

	wait_queue_head_t read_wq;
	struct mutex read_mutex;
	spinlock_t irq_lock;
	bool irq_enabled;
};

static void pn551_disable_irq_nosync(struct sailfish_pn551 *dev)
{
	unsigned long flags;

	spin_lock_irqsave(&dev->irq_lock, flags);
	if (dev->irq_enabled) {
		disable_irq_nosync(dev->irq);
		dev->irq_enabled = false;
	}
	spin_unlock_irqrestore(&dev->irq_lock, flags);
}

static void pn551_enable_irq(struct sailfish_pn551 *dev)
{
	unsigned long flags;

	spin_lock_irqsave(&dev->irq_lock, flags);
	if (!dev->irq_enabled) {
		dev->irq_enabled = true;
		enable_irq(dev->irq);
	}
	spin_unlock_irqrestore(&dev->irq_lock, flags);
}

static irqreturn_t pn551_irq_handler(int irq, void *data)
{
	struct sailfish_pn551 *dev = data;

	pn551_disable_irq_nosync(dev);
	wake_up(&dev->read_wq);
	return IRQ_HANDLED;
}

static int pn551_open(struct inode *inode, struct file *filp)
{
	struct miscdevice *misc = filp->private_data;
	struct sailfish_pn551 *dev = container_of(misc, struct sailfish_pn551, misc);

	filp->private_data = dev;
	return 0;
}

static __poll_t pn551_poll(struct file *filp, poll_table *wait)
{
	struct sailfish_pn551 *dev = filp->private_data;

	poll_wait(filp, &dev->read_wq, wait);

	if (gpiod_get_value_cansleep(dev->irq_gpio) > 0)
		return EPOLLIN | EPOLLRDNORM;

	pn551_enable_irq(dev);

	if (gpiod_get_value_cansleep(dev->irq_gpio) > 0) {
		pn551_disable_irq_nosync(dev);
		return EPOLLIN | EPOLLRDNORM;
	}

	return 0;
}

static ssize_t pn551_read(struct file *filp, char __user *buf,
			  size_t count, loff_t *offset)
{
	struct sailfish_pn551 *dev = filp->private_data;
	u8 tmp[PN544_MAX_NCI_FRAME];
	int ret;
	size_t total;

	if (count < 3)
		return -EINVAL;
	if (count > sizeof(tmp))
		count = sizeof(tmp);

	mutex_lock(&dev->read_mutex);

	if (!gpiod_get_value_cansleep(dev->irq_gpio)) {
		if (filp->f_flags & O_NONBLOCK) {
			ret = -EAGAIN;
			goto out_unlock;
		}

		while (!gpiod_get_value_cansleep(dev->irq_gpio)) {
			pn551_enable_irq(dev);
			ret = wait_event_interruptible(dev->read_wq,
						       gpiod_get_value_cansleep(dev->irq_gpio) > 0);
			pn551_disable_irq_nosync(dev);
			if (ret)
				goto out_unlock;
		}
	}

	/* Read 3-byte NCI header */
	ret = i2c_master_recv(dev->client, tmp, 3);
	if (ret != 3) {
		dev_err(&dev->client->dev, "i2c header recv failed: %d\n", ret);
		ret = (ret < 0) ? ret : -EIO;
		goto out_unlock;
	}

	total = 3 + tmp[2];
	if (total > sizeof(tmp)) {
		dev_err(&dev->client->dev, "invalid NCI length %u\n", tmp[2]);
		ret = -EIO;
		goto out_unlock;
	}

	if (tmp[2] > 0) {
		ret = i2c_master_recv(dev->client, tmp + 3, tmp[2]);
		if (ret != tmp[2]) {
			dev_err(&dev->client->dev, "i2c payload recv failed: %d (expected %u)\n",
				ret, tmp[2]);
			ret = (ret < 0) ? ret : -EIO;
			goto out_unlock;
		}
	}

	if (total > count)
		total = count;

	if (copy_to_user(buf, tmp, total)) {
		ret = -EFAULT;
		goto out_unlock;
	}

	ret = (int)total;

out_unlock:
	mutex_unlock(&dev->read_mutex);
	return ret;
}

static ssize_t pn551_write(struct file *filp, const char __user *buf,
			   size_t count, loff_t *offset)
{
	struct sailfish_pn551 *dev = filp->private_data;
	u8 tmp[PN544_MAX_NCI_FRAME];
	int ret = 0, retry;

	if (count == 0 || count > sizeof(tmp))
		return -EINVAL;

	if (copy_from_user(tmp, buf, count))
		return -EFAULT;

	for (retry = 0; retry < 3; retry++) {
		ret = i2c_master_send(dev->client, tmp, count);
		if (ret == (int)count)
			return ret;
		usleep_range(2000, 3000);
	}

	dev_err(&dev->client->dev, "i2c send failed: %d (len=%zu)\n", ret, count);
	return (ret < 0) ? ret : -EIO;
}

static long pn551_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct sailfish_pn551 *dev = filp->private_data;

	if (cmd != PN544_SET_PWR)
		return -ENOTTY;

	switch (arg) {
	case 0:
		/* Power off */
		gpiod_set_value_cansleep(dev->fwdl_gpio, 0);
		gpiod_set_value_cansleep(dev->ven_gpio, 0);
		msleep(10);
		break;
	case 1:
		/* Power on (normal NCI mode) */
		gpiod_set_value_cansleep(dev->fwdl_gpio, 0);
		gpiod_set_value_cansleep(dev->ven_gpio, 1);
		msleep(10);
		break;
	case 2:
		/* Firmware download mode */
		gpiod_set_value_cansleep(dev->fwdl_gpio, 1);
		gpiod_set_value_cansleep(dev->ven_gpio, 0);
		msleep(10);
		gpiod_set_value_cansleep(dev->ven_gpio, 1);
		msleep(10);
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static const struct file_operations pn551_fops = {
	.owner = THIS_MODULE,
	.open = pn551_open,
	.read = pn551_read,
	.write = pn551_write,
	.poll = pn551_poll,
	.unlocked_ioctl = pn551_ioctl,
	.compat_ioctl = pn551_ioctl,
};

static int sailfish_pn551_probe(struct i2c_client *client)
{
	struct sailfish_pn551 *dev;
	int ret;

	dev = devm_kzalloc(&client->dev, sizeof(*dev), GFP_KERNEL);
	if (!dev)
		return -ENOMEM;

	dev->client = client;
	init_waitqueue_head(&dev->read_wq);
	mutex_init(&dev->read_mutex);
	spin_lock_init(&dev->irq_lock);

	dev->ven_gpio = devm_gpiod_get(&client->dev, "ven", GPIOD_OUT_LOW);
	if (IS_ERR(dev->ven_gpio))
		return dev_err_probe(&client->dev, PTR_ERR(dev->ven_gpio),
				     "failed to get ven gpio\n");

	dev->fwdl_gpio = devm_gpiod_get(&client->dev, "fwdl", GPIOD_OUT_LOW);
	if (IS_ERR(dev->fwdl_gpio))
		return dev_err_probe(&client->dev, PTR_ERR(dev->fwdl_gpio),
				     "failed to get fwdl gpio\n");

	dev->irq_gpio = devm_gpiod_get(&client->dev, "irq", GPIOD_IN);
	if (IS_ERR(dev->irq_gpio))
		return dev_err_probe(&client->dev, PTR_ERR(dev->irq_gpio),
				     "failed to get irq gpio\n");

	dev->irq = gpiod_to_irq(dev->irq_gpio);
	if (dev->irq < 0)
		return dev_err_probe(&client->dev, dev->irq,
				     "failed to map irq gpio\n");

	dev->irq_enabled = true;
	ret = devm_request_irq(&client->dev, dev->irq, pn551_irq_handler,
			       IRQF_TRIGGER_HIGH, "pn551-nfc", dev);
	if (ret)
		return dev_err_probe(&client->dev, ret,
				     "failed to request irq %d\n", dev->irq);
	pn551_disable_irq_nosync(dev);

	dev->misc.minor = MISC_DYNAMIC_MINOR;
	dev->misc.name = "pn544";
	dev->misc.fops = &pn551_fops;
	dev->misc.mode = 0660;

	ret = misc_register(&dev->misc);
	if (ret)
		return dev_err_probe(&client->dev, ret,
				     "failed to register /dev/pn544\n");

	i2c_set_clientdata(client, dev);
	dev_info(&client->dev, "NXP PN551 NFC ready at I2C 0x%02x (irq=%d, /dev/pn544)\n",
		 client->addr, dev->irq);
	return 0;
}

static void sailfish_pn551_remove(struct i2c_client *client)
{
	struct sailfish_pn551 *dev = i2c_get_clientdata(client);

	pn551_disable_irq_nosync(dev);
	gpiod_set_value_cansleep(dev->ven_gpio, 0);
	misc_deregister(&dev->misc);
}

static const struct of_device_id sailfish_pn551_of_match[] = {
	{ .compatible = "nxp,pn551-nfc" },
	{ }
};
MODULE_DEVICE_TABLE(of, sailfish_pn551_of_match);

static const struct i2c_device_id sailfish_pn551_id[] = {
	{ "pn551-nfc" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, sailfish_pn551_id);

static struct i2c_driver sailfish_pn551_driver = {
	.driver = {
		.name = "sailfish-pn551-nfc",
		.of_match_table = sailfish_pn551_of_match,
	},
	.probe = sailfish_pn551_probe,
	.remove = sailfish_pn551_remove,
	.id_table = sailfish_pn551_id,
};
module_i2c_driver(sailfish_pn551_driver);

MODULE_DESCRIPTION("Minimal NXP PN551 I2C NCI driver for Google Pixel (sailfish)");
MODULE_LICENSE("GPL");
