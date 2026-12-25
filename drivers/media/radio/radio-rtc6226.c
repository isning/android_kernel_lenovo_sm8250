// SPDX-License-Identifier: GPL-2.0-only
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>
#include <linux/videodev2.h>
#include <linux/wait.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fh.h>
#include <media/v4l2-ioctl.h>

#define RTC6226_REG_DEVICEID		0x00
#define RTC6226_REG_CHIPID		0x01
#define RTC6226_REG_MPXCFG		0x02
#define MPXCFG_DIS_SMUTE		BIT(15)
#define MPXCFG_DIS_MUTE			BIT(14)
#define MPXCFG_VOLUME_MASK		GENMASK(3, 0)
#define RTC6226_REG_CHANNEL		0x03
#define CHANNEL_TUNE			BIT(15)
#define RTC6226_REG_SYSCFG		0x04
#define SYSCFG_STDIRQEN			BIT(14)
#define RTC6226_REG_SEEKCFG1		0x05
#define SEEKCFG1_SEEK			BIT(15)
#define SEEKCFG1_SEEKUP			BIT(14)
#define SEEKCFG1_SKMODE			BIT(13)
#define SEEKCFG1_RSSI_TH_SHIFT		8
#define RTC6226_REG_POWERCFG		0x06
#define POWERCFG_ENABLE			BIT(15)
#define POWERCFG_DISABLE		BIT(14)
#define RTC6226_REG_STATUS		0x0A
#define STATUS_STD			BIT(14)
#define STATUS_SF			BIT(13)
#define STATUS_SI			BIT(10)
#define RTC6226_REG_RSSI		0x0B
#define RSSI_MASK			GENMASK(7, 0)
#define FREQ_MIN_KHZ			87500
#define FREQ_MAX_KHZ			108000
#define KHZ_TO_V4L2(khz)		((khz) * 16)
#define V4L2_TO_KHZ(v)			((v) / 16)

struct rtc6226_radio {
	struct v4l2_device v4l2_dev;
	struct video_device vdev;
	struct v4l2_ctrl_handler ctrl_handler;
	struct i2c_client *client;
	struct regulator *vdd;
	struct regulator *vio;
	struct mutex lock;
	wait_queue_head_t waitq;
	u16 regs[16];
	u32 freq_khz;
	bool powered;
	bool muted;
	u8 volume;
};

static int rtc6226_write_raw(struct rtc6226_radio *radio, u8 reg, u16 val)
{
	u8 buf[3] = { reg, (u8)(val >> 8), (u8)(val & 0xff) };
	struct i2c_msg msg = { .addr = radio->client->addr, .flags = 0, .len = sizeof(buf), .buf = buf };
	if (i2c_transfer(radio->client->adapter, &msg, 1) != 1) return -EIO;
	if (reg < ARRAY_SIZE(radio->regs)) radio->regs[reg] = val;
	return 0;
}

static int rtc6226_read_reg(struct rtc6226_radio *radio, u8 reg, u16 *val)
{
	u8 r = reg, buf[2] = { 0, 0 };
	struct i2c_msg msgs[2] = {
		{ .addr = radio->client->addr, .flags = 0, .len = 1, .buf = &r },
		{ .addr = radio->client->addr, .flags = I2C_M_RD, .len = 2, .buf = buf },
	};
	if (i2c_transfer(radio->client->adapter, msgs, 2) != 2) return -EIO;
	*val = ((u16)buf[0] << 8) | buf[1];
	if (reg < ARRAY_SIZE(radio->regs)) radio->regs[reg] = *val;
	return 0;
}

static int rtc6226_set_freq_khz(struct rtc6226_radio *radio, u32 khz)
{
	u16 ch;
	int rc;
	khz = clamp_t(u32, khz, FREQ_MIN_KHZ, FREQ_MAX_KHZ);
	ch = (u16)(khz / 10);
	rc = rtc6226_write_raw(radio, RTC6226_REG_CHANNEL, ch);
	if (rc < 0) return rc;
	rc = rtc6226_write_raw(radio, RTC6226_REG_CHANNEL, ch | CHANNEL_TUNE);
	if (rc < 0) return rc;
	wait_event_timeout(radio->waitq, (rtc6226_read_reg(radio, RTC6226_REG_STATUS, &ch) == 0) && (ch & STATUS_STD), msecs_to_jiffies(150));
	rtc6226_write_raw(radio, RTC6226_REG_CHANNEL, radio->regs[RTC6226_REG_CHANNEL] & ~CHANNEL_TUNE);
	radio->freq_khz = khz;
	return 0;
}

static int rtc6226_power_on(struct rtc6226_radio *radio)
{
	u16 devid = 0, chipid = 0, mpx;
	int rc;
	if (radio->powered) return 0;
	if (radio->vdd) { rc = regulator_enable(radio->vdd); if (rc < 0) return rc; }
	if (radio->vio) {
		rc = regulator_enable(radio->vio);
		if (rc < 0) { if (radio->vdd) regulator_disable(radio->vdd); return rc; }
	}
	usleep_range(5000, 7000);
	rc = rtc6226_write_raw(radio, RTC6226_REG_DEVICEID, 0x96AA);
	if (rc < 0) goto err_reg;
	msleep(30);
	rtc6226_read_reg(radio, RTC6226_REG_DEVICEID, &devid);
	rtc6226_read_reg(radio, RTC6226_REG_CHIPID, &chipid);
	rtc6226_write_raw(radio, 0x40, 0x0038);
	rtc6226_write_raw(radio, 0x8E, 0xC100);
	rtc6226_write_raw(radio, RTC6226_REG_POWERCFG, POWERCFG_ENABLE | 0x0500);
	msleep(80);
	mpx = MPXCFG_DIS_SMUTE | (radio->muted ? 0 : MPXCFG_DIS_MUTE) | (radio->volume & MPXCFG_VOLUME_MASK);
	rtc6226_write_raw(radio, RTC6226_REG_MPXCFG, mpx);
	rtc6226_write_raw(radio, RTC6226_REG_SYSCFG, SYSCFG_STDIRQEN);
	radio->powered = true;
	rtc6226_set_freq_khz(radio, radio->freq_khz);
	return 0;
err_reg:
	if (radio->vio) regulator_disable(radio->vio);
	if (radio->vdd) regulator_disable(radio->vdd);
	return rc;
}

static void rtc6226_power_off(struct rtc6226_radio *radio)
{
	if (!radio->powered) return;
	rtc6226_write_raw(radio, RTC6226_REG_POWERCFG, POWERCFG_ENABLE | POWERCFG_DISABLE);
	usleep_range(5000, 8000);
	if (radio->vio) regulator_disable(radio->vio);
	if (radio->vdd) regulator_disable(radio->vdd);
	radio->powered = false;
}

static irqreturn_t rtc6226_irq_handler(int irq, void *data)
{
	struct rtc6226_radio *radio = data;
	wake_up_interruptible(&radio->waitq);
	return IRQ_HANDLED;
}

static int rtc6226_vidioc_querycap(struct file *file, void *priv, struct v4l2_capability *cap)
{
	strscpy(cap->driver, "radio-rtc6226", sizeof(cap->driver));
	strscpy(cap->card, "Richwave RTC6226 FM Receiver", sizeof(cap->card));
	return 0;
}

static int rtc6226_vidioc_g_tuner(struct file *file, void *priv, struct v4l2_tuner *v)
{
	struct rtc6226_radio *radio = video_drvdata(file);
	u16 status = 0, rssi = 0;
	if (v->index > 0) return -EINVAL;
	strscpy(v->name, "FM", sizeof(v->name));
	v->type = V4L2_TUNER_RADIO;
	v->rangelow = KHZ_TO_V4L2(FREQ_MIN_KHZ);
	v->rangehigh = KHZ_TO_V4L2(FREQ_MAX_KHZ);
	v->capability = V4L2_TUNER_CAP_LOW | V4L2_TUNER_CAP_STEREO | V4L2_TUNER_CAP_HWSEEK_BOUNDED | V4L2_TUNER_CAP_HWSEEK_WRAP;
	mutex_lock(&radio->lock);
	if (radio->powered) {
		rtc6226_read_reg(radio, RTC6226_REG_STATUS, &status);
		rtc6226_read_reg(radio, RTC6226_REG_RSSI, &rssi);
	}
	mutex_unlock(&radio->lock);
	v->rxsubchans = (status & STATUS_SI) ? V4L2_TUNER_SUB_STEREO : V4L2_TUNER_SUB_MONO;
	v->audmode = V4L2_TUNER_MODE_STEREO;
	v->signal = (rssi & RSSI_MASK) << 8;
	return 0;
}

static int rtc6226_vidioc_s_tuner(struct file *file, const struct v4l2_tuner *v) { return v->index == 0 ? 0 : -EINVAL; }

static int rtc6226_vidioc_g_frequency(struct file *file, void *priv, struct v4l2_frequency *f)
{
	struct rtc6226_radio *radio = video_drvdata(file);
	if (f->tuner != 0) return -EINVAL;
	f->type = V4L2_TUNER_RADIO;
	f->frequency = KHZ_TO_V4L2(radio->freq_khz);
	return 0;
}

static int rtc6226_vidioc_s_frequency(struct file *file, const struct v4l2_frequency *f)
{
	struct rtc6226_radio *radio = video_drvdata(file);
	int rc;
	if (f->tuner != 0 || f->type != V4L2_TUNER_RADIO) return -EINVAL;
	mutex_lock(&radio->lock);
	rc = rtc6226_power_on(radio);
	if (rc == 0) rc = rtc6226_set_freq_khz(radio, V4L2_TO_KHZ(f->frequency));
	mutex_unlock(&radio->lock);
	return rc;
}

static int rtc6226_vidioc_s_hw_freq_seek(struct file *file, const struct v4l2_hw_freq_seek *seek)
{
	struct rtc6226_radio *radio = video_drvdata(file);
	u16 cfg, st = 0;
	int rc;
	if (seek->tuner != 0) return -EINVAL;
	mutex_lock(&radio->lock);
	rc = rtc6226_power_on(radio);
	if (rc < 0) goto out;
	cfg = (0x08 << SEEKCFG1_RSSI_TH_SHIFT) | (seek->seek_upward ? SEEKCFG1_SEEKUP : 0) | (seek->wrap_around ? 0 : SEEKCFG1_SKMODE);
	rtc6226_write_raw(radio, RTC6226_REG_SEEKCFG1, cfg | SEEKCFG1_SEEK);
	wait_event_interruptible_timeout(radio->waitq, (rtc6226_read_reg(radio, RTC6226_REG_STATUS, &st) == 0) && (st & STATUS_STD), msecs_to_jiffies(3000));
	rtc6226_write_raw(radio, RTC6226_REG_SEEKCFG1, cfg);
	if (st & STATUS_SF) rc = -ENODATA;
out:
	mutex_unlock(&radio->lock);
	return rc;
}

static int rtc6226_s_ctrl(struct v4l2_ctrl *ctrl)
{
	struct rtc6226_radio *radio = container_of(ctrl->handler, struct rtc6226_radio, ctrl_handler);
	mutex_lock(&radio->lock);
	if (ctrl->id == V4L2_CID_AUDIO_MUTE) radio->muted = ctrl->val;
	else if (ctrl->id == V4L2_CID_AUDIO_VOLUME) radio->volume = ctrl->val & 0x0f;
	else { mutex_unlock(&radio->lock); return -EINVAL; }
	if (radio->powered)
		rtc6226_write_raw(radio, RTC6226_REG_MPXCFG, MPXCFG_DIS_SMUTE | (radio->muted ? 0 : MPXCFG_DIS_MUTE) | (radio->volume & MPXCFG_VOLUME_MASK));
	mutex_unlock(&radio->lock);
	return 0;
}

static const struct v4l2_ctrl_ops rtc6226_ctrl_ops = { .s_ctrl = rtc6226_s_ctrl };
static int rtc6226_fop_open(struct file *file) { return v4l2_fh_open(file); }
static int rtc6226_fop_release(struct file *file)
{
	struct rtc6226_radio *radio = video_drvdata(file);
	int rc = v4l2_fh_release(file);
	mutex_lock(&radio->lock);
	if (v4l2_fh_is_singular_file(file)) rtc6226_power_off(radio);
	mutex_unlock(&radio->lock);
	return rc;
}

static const struct v4l2_file_operations rtc6226_fops = {
	.owner = THIS_MODULE, .open = rtc6226_fop_open, .release = rtc6226_fop_release, .unlocked_ioctl = video_ioctl2,
};
static const struct v4l2_ioctl_ops rtc6226_ioctl_ops = {
	.vidioc_querycap = rtc6226_vidioc_querycap, .vidioc_g_tuner = rtc6226_vidioc_g_tuner,
	.vidioc_s_tuner = rtc6226_vidioc_s_tuner, .vidioc_g_frequency = rtc6226_vidioc_g_frequency,
	.vidioc_s_frequency = rtc6226_vidioc_s_frequency, .vidioc_s_hw_freq_seek = rtc6226_vidioc_s_hw_freq_seek,
};

static int rtc6226_probe(struct i2c_client *client)
{
	struct rtc6226_radio *radio = devm_kzalloc(&client->dev, sizeof(*radio), GFP_KERNEL);
	int rc;
	if (!radio) return -ENOMEM;
	radio->client = client;
	radio->freq_khz = 87500;
	radio->volume = 12;
	mutex_init(&radio->lock);
	init_waitqueue_head(&radio->waitq);
	radio->vdd = devm_regulator_get_optional(&client->dev, "vdd");
	if (IS_ERR(radio->vdd)) radio->vdd = NULL;
	radio->vio = devm_regulator_get_optional(&client->dev, "vio");
	if (IS_ERR(radio->vio)) radio->vio = NULL;
	rc = v4l2_device_register(&client->dev, &radio->v4l2_dev);
	if (rc < 0) return rc;
	v4l2_ctrl_handler_init(&radio->ctrl_handler, 2);
	v4l2_ctrl_new_std(&radio->ctrl_handler, &rtc6226_ctrl_ops, V4L2_CID_AUDIO_MUTE, 0, 1, 1, 0);
	v4l2_ctrl_new_std(&radio->ctrl_handler, &rtc6226_ctrl_ops, V4L2_CID_AUDIO_VOLUME, 0, 15, 1, 12);
	if (radio->ctrl_handler.error) { rc = radio->ctrl_handler.error; goto err_ctrl; }
	radio->v4l2_dev.ctrl_handler = &radio->ctrl_handler;
	if (client->irq > 0)
		devm_request_threaded_irq(&client->dev, client->irq, NULL, rtc6226_irq_handler, IRQF_TRIGGER_FALLING | IRQF_ONESHOT, "rtc6226", radio);
	strscpy(radio->vdev.name, "Richwave RTC6226 FM", sizeof(radio->vdev.name));
	radio->vdev.v4l2_dev = &radio->v4l2_dev;
	radio->vdev.fops = &rtc6226_fops;
	radio->vdev.ioctl_ops = &rtc6226_ioctl_ops;
	radio->vdev.release = video_device_release_empty;
	radio->vdev.lock = &radio->lock;
	radio->vdev.device_caps = V4L2_CAP_TUNER | V4L2_CAP_RADIO | V4L2_CAP_HW_FREQ_SEEK;
	video_set_drvdata(&radio->vdev, radio);
	rc = video_register_device(&radio->vdev, VFL_TYPE_RADIO, -1);
	if (rc < 0) goto err_ctrl;
	return 0;
err_ctrl:
	v4l2_ctrl_handler_free(&radio->ctrl_handler);
	v4l2_device_unregister(&radio->v4l2_dev);
	return rc;
}

static void rtc6226_remove(struct i2c_client *client)
{
	struct v4l2_device *v4l2_dev = i2c_get_clientdata(client);
	struct rtc6226_radio *radio = container_of(v4l2_dev, struct rtc6226_radio, v4l2_dev);
	video_unregister_device(&radio->vdev);
	rtc6226_power_off(radio);
	v4l2_ctrl_handler_free(&radio->ctrl_handler);
	v4l2_device_unregister(&radio->v4l2_dev);
}

static const struct of_device_id rtc6226_of_match[] = {
	{ .compatible = "richwave,rtc6226" }, { .compatible = "rtc6226" }, { }
};
MODULE_DEVICE_TABLE(of, rtc6226_of_match);

static struct i2c_driver rtc6226_i2c_driver = {
	.driver = { .name = "radio-rtc6226", .of_match_table = rtc6226_of_match },
	.probe = rtc6226_probe, .remove = rtc6226_remove,
};
module_i2c_driver(rtc6226_i2c_driver);
MODULE_DESCRIPTION("Richwave RTC6226 I2C FM Radio Receiver V4L2 Driver");
MODULE_LICENSE("GPL");
