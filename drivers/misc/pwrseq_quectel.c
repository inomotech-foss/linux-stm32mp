// SPDX-License-Identifier: GPL-2.0-only
/*
 * Quectel Modems GPIO Power sequences
 *
 * Copyright (C) 2026 Victor Bertin <victor.bertin@b-on.com>
 */
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/devm-helpers.h>
#include <linux/gpio/consumer.h>
#include <linux/iopoll.h>
#include <linux/jiffies.h>
#include <linux/kstrtox.h>
#include <linux/ktime.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/regulator/consumer.h>
#include <linux/suspend.h>
#include <linux/sysfs.h>
#include <linux/usb.h>
#include <linux/workqueue.h>

#define QUECTEL_USB_VENDOR_ID	0x2c7c
/* VBUS at the modem is far below the level of the disconnect by then */
#define VBUS_OFF_TIMEOUT_MS	2000
/* The modem enumerates within a second of VBUS coming back */
#define USB_BACK_TIMEOUT_MS	2000
/* A modem that starts takes several seconds to reach USB */
#define USB_START_TIMEOUT_MS	30000
/* VBUS switched on again right after the cut stays off on the TCU Nova */
#define VBUS_OFF_MIN_MS		100
#define STATUS_POLL_MS		50

struct pwrseq_quectel_data {
	u32 power_on_pulse_ms;
	u32 power_off_pulse_ms;
	u32 reset_pulse_ms;
	/* Longest power-down after the power off pulse */
	u32 power_down_ms;
};

struct pwrseq_quectel {
	struct device *dev;
	struct mutex lock;
	struct gpio_desc *power_gpio;
	struct gpio_desc *reset_gpio;
	struct gpio_desc *status_gpio;
	struct regulator *vbus;
	struct notifier_block pm_nb;
	struct notifier_block usb_nb;
	struct completion left_usb;
	struct delayed_work usb_check;
	bool vbus_off;
	ktime_t vbus_cut;
	bool vbus_cycled;
	bool restarted;
	struct delayed_work power_watch;
	unsigned long power_watch_end;
	u32 power_on_pulse_ms;
	u32 power_off_pulse_ms;
	u32 reset_pulse_ms;
	u32 power_down_ms;
};

static void pwrseq_quectel_pulse(struct gpio_desc *gpiod, u32 pulse_ms)
{
	gpiod_set_value_cansleep(gpiod, 1);
	msleep(pulse_ms);
	gpiod_set_value_cansleep(gpiod, 0);
}

static bool pwrseq_quectel_is_on(struct pwrseq_quectel *pwrseq)
{
	return gpiod_get_value_cansleep(pwrseq->status_gpio) > 0;
}

static void pwrseq_quectel_power_on(struct pwrseq_quectel *pwrseq)
{
	dev_info(pwrseq->dev, "modem power on\n");
	pwrseq_quectel_pulse(pwrseq->power_gpio, pwrseq->power_on_pulse_ms);
}

static void pwrseq_quectel_reset(struct pwrseq_quectel *pwrseq)
{
	dev_info(pwrseq->dev, "modem reset\n");
	pwrseq_quectel_pulse(pwrseq->reset_gpio, pwrseq->reset_pulse_ms);
}

static void pwrseq_quectel_power_watch(struct work_struct *work)
{
	struct pwrseq_quectel *pwrseq =
		container_of(to_delayed_work(work), struct pwrseq_quectel,
			     power_watch);

	guard(mutex)(&pwrseq->lock);

	if (!pwrseq_quectel_is_on(pwrseq)) {
		dev_info(pwrseq->dev, "modem was powering down\n");
		/* A modem that starts attaches to USB on its own */
		if (pwrseq->vbus)
			cancel_delayed_work(&pwrseq->usb_check);
		pwrseq_quectel_power_on(pwrseq);
	} else if (time_before(jiffies, pwrseq->power_watch_end)) {
		queue_delayed_work(system_freezable_wq, &pwrseq->power_watch,
				   msecs_to_jiffies(STATUS_POLL_MS));
	}
}

/*
 * PWRKEY toggles the modem. After a reset that skipped the shutdown callback
 * the modem still runs and the power on pulse would switch it off. STATUS
 * shows a modem that is powering down as on too. Such a modem needs the pulse
 * once it is off, so watch STATUS for the time a power-down takes. A modem that
 * is still on after that time kept running and has to be on USB.
 */
static void pwrseq_quectel_ensure_on(struct pwrseq_quectel *pwrseq)
{
	if (!pwrseq->status_gpio || !pwrseq_quectel_is_on(pwrseq)) {
		pwrseq_quectel_power_on(pwrseq);
		return;
	}

	dev_info(pwrseq->dev, "modem already on\n");
	pwrseq->power_watch_end =
		jiffies + msecs_to_jiffies(pwrseq->power_down_ms);
	queue_delayed_work(system_freezable_wq, &pwrseq->power_watch,
			   msecs_to_jiffies(STATUS_POLL_MS));
	if (pwrseq->vbus && IS_ENABLED(CONFIG_USB))
		queue_delayed_work(system_long_wq, &pwrseq->usb_check,
				   msecs_to_jiffies(pwrseq->power_down_ms));
}

static void pwrseq_quectel_power_off(struct pwrseq_quectel *pwrseq)
{
	int on;

	if (pwrseq->status_gpio && !pwrseq_quectel_is_on(pwrseq)) {
		dev_info(pwrseq->dev, "modem already off\n");
		return;
	}

	dev_info(pwrseq->dev, "modem power off\n");
	pwrseq_quectel_pulse(pwrseq->power_gpio, pwrseq->power_off_pulse_ms);

	if (!pwrseq->status_gpio)
		return;

	/*
	 * After a restart the probe reads STATUS, which shows the modem as on
	 * until the end of the power-down.
	 */
	if (read_poll_timeout(gpiod_get_value_cansleep, on, on <= 0,
			      STATUS_POLL_MS * USEC_PER_MSEC,
			      pwrseq->power_down_ms * USEC_PER_MSEC, false,
			      pwrseq->status_gpio))
		dev_warn(pwrseq->dev,
			 "modem still on %u ms after the power off pulse\n",
			 pwrseq->power_down_ms);
}

static ssize_t power_on_pulse_ms_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	struct pwrseq_quectel *pwrseq = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", pwrseq->power_on_pulse_ms);
}

static ssize_t power_on_pulse_ms_store(struct device *dev,
				       struct device_attribute *attr,
				       const char *buf, size_t count)
{
	struct pwrseq_quectel *pwrseq = dev_get_drvdata(dev);
	int ret;

	ret = kstrtou32(buf, 0, &pwrseq->power_on_pulse_ms);
	if (ret)
		return ret;

	return count;
}
static DEVICE_ATTR_RW(power_on_pulse_ms);

static ssize_t power_off_pulse_ms_show(struct device *dev,
				       struct device_attribute *attr, char *buf)
{
	struct pwrseq_quectel *pwrseq = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", pwrseq->power_off_pulse_ms);
}

static ssize_t power_off_pulse_ms_store(struct device *dev,
					struct device_attribute *attr,
					const char *buf, size_t count)
{
	struct pwrseq_quectel *pwrseq = dev_get_drvdata(dev);
	int ret;

	ret = kstrtou32(buf, 0, &pwrseq->power_off_pulse_ms);
	if (ret)
		return ret;

	return count;
}
static DEVICE_ATTR_RW(power_off_pulse_ms);

static ssize_t reset_pulse_ms_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct pwrseq_quectel *pwrseq = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", pwrseq->reset_pulse_ms);
}

static ssize_t reset_pulse_ms_store(struct device *dev,
				    struct device_attribute *attr,
				    const char *buf, size_t count)
{
	struct pwrseq_quectel *pwrseq = dev_get_drvdata(dev);
	int ret;

	ret = kstrtou32(buf, 0, &pwrseq->reset_pulse_ms);
	if (ret)
		return ret;

	return count;
}
static DEVICE_ATTR_RW(reset_pulse_ms);

static ssize_t reset_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct pwrseq_quectel *pwrseq = dev_get_drvdata(dev);

	if (!sysfs_streq(buf, "reset")) {
		dev_err(dev,
			"attempt to trigger modem reset with invalid keyword '%s'\n",
			buf);
		return -EINVAL;
	}

	if (!pwrseq->reset_gpio)
		return -ENODEV;

	guard(mutex)(&pwrseq->lock);

	pwrseq_quectel_reset(pwrseq);

	return count;
}
static DEVICE_ATTR_WO(reset);

static struct attribute *pwrseq_quectel_attrs[] = {
	&dev_attr_power_on_pulse_ms.attr, &dev_attr_power_off_pulse_ms.attr,
	&dev_attr_reset_pulse_ms.attr, &dev_attr_reset.attr, NULL
};
ATTRIBUTE_GROUPS(pwrseq_quectel);

#if IS_ENABLED(CONFIG_USB)
static int pwrseq_quectel_is_modem(struct usb_device *udev, void *data)
{
	return le16_to_cpu(udev->descriptor.idVendor) == QUECTEL_USB_VENDOR_ID;
}

static bool pwrseq_quectel_on_usb(void)
{
	return usb_for_each_dev(NULL, pwrseq_quectel_is_modem);
}

static int pwrseq_quectel_usb_notify(struct notifier_block *nb,
				     unsigned long action, void *data)
{
	struct pwrseq_quectel *pwrseq =
		container_of(nb, struct pwrseq_quectel, usb_nb);

	if (action == USB_DEVICE_REMOVE && pwrseq_quectel_is_modem(data, NULL))
		complete(&pwrseq->left_usb);

	return NOTIFY_OK;
}

static void pwrseq_quectel_usb_register(struct pwrseq_quectel *pwrseq)
{
	pwrseq->usb_nb.notifier_call = pwrseq_quectel_usb_notify;
	usb_register_notify(&pwrseq->usb_nb);
}

static void pwrseq_quectel_usb_unregister(struct pwrseq_quectel *pwrseq)
{
	usb_unregister_notify(&pwrseq->usb_nb);
}
#else
static bool pwrseq_quectel_on_usb(void)
{
	return false;
}

static void pwrseq_quectel_usb_register(struct pwrseq_quectel *pwrseq)
{
}

static void pwrseq_quectel_usb_unregister(struct pwrseq_quectel *pwrseq)
{
}
#endif

/*
 * The USB core has to handle the disconnect before tasks freeze. A modem that
 * is still on the bus by then stalls the resume and can stay off USB after it.
 */
static void pwrseq_quectel_wait_left_usb(struct pwrseq_quectel *pwrseq)
{
	ktime_t cut = ktime_get();

	if (wait_for_completion_timeout(&pwrseq->left_usb,
					msecs_to_jiffies(VBUS_OFF_TIMEOUT_MS)))
		dev_info(pwrseq->dev,
			 "modem left USB %lld ms after the VBUS cut\n",
			 ktime_ms_delta(ktime_get(), cut));
	else
		dev_warn(pwrseq->dev,
			 "modem still on USB %u ms after the VBUS cut\n",
			 VBUS_OFF_TIMEOUT_MS);
}

static void pwrseq_quectel_wait_vbus_off(struct pwrseq_quectel *pwrseq)
{
	s64 off_ms = ktime_ms_delta(ktime_get_boottime(), pwrseq->vbus_cut);

	if (off_ms < VBUS_OFF_MIN_MS)
		msleep(VBUS_OFF_MIN_MS - off_ms);
}

static int pwrseq_quectel_set_vbus(struct pwrseq_quectel *pwrseq, bool on)
{
	int ret;

	if (on) {
		pwrseq_quectel_wait_vbus_off(pwrseq);
		ret = regulator_enable(pwrseq->vbus);
	} else {
		ret = regulator_disable(pwrseq->vbus);
		pwrseq->vbus_cut = ktime_get_boottime();
	}
	if (ret) {
		dev_err(pwrseq->dev, "failed to %s VBUS: %d\n",
			on ? "restore" : "cut", ret);
		return ret;
	}

	pwrseq->vbus_off = !on;
	dev_info(pwrseq->dev, "modem VBUS %s\n", on ? "on" : "off");

	return 0;
}

/*
 * PWRKEY toggles the modem, so the power on pulse has to wait until STATUS
 * shows the modem as off. A modem that ignores the power off pulse still
 * takes a reset and starts again by itself.
 */
static void pwrseq_quectel_restart(struct pwrseq_quectel *pwrseq)
{
	if (!pwrseq->power_gpio || !pwrseq->status_gpio) {
		dev_err(pwrseq->dev,
			"modem not back on USB after a VBUS cycle\n");
		return;
	}

	dev_warn(pwrseq->dev,
		 "modem not back on USB after a VBUS cycle, restarting it\n");
	/* The watch would answer this power-down with a pulse of its own */
	cancel_delayed_work_sync(&pwrseq->power_watch);

	guard(mutex)(&pwrseq->lock);

	pwrseq_quectel_power_off(pwrseq);
	if (!pwrseq_quectel_is_on(pwrseq))
		pwrseq_quectel_power_on(pwrseq);
	else if (pwrseq->reset_gpio)
		pwrseq_quectel_reset(pwrseq);
	else
		return;

	pwrseq->restarted = true;
	queue_delayed_work(system_long_wq, &pwrseq->usb_check,
			   msecs_to_jiffies(USB_START_TIMEOUT_MS));
}

/*
 * A modem that was still on the bus when the system went to sleep can stay
 * off USB after the resume, and so can a modem that kept running through a
 * reset. It comes back once VBUS went away and returned. A modem that still
 * stays away gets restarted.
 */
static void pwrseq_quectel_usb_check(struct work_struct *work)
{
	struct pwrseq_quectel *pwrseq =
		container_of(to_delayed_work(work), struct pwrseq_quectel,
			     usb_check);

	if (pwrseq_quectel_on_usb())
		return;

	if (pwrseq->restarted) {
		dev_err(pwrseq->dev, "modem not back on USB after a restart\n");
		return;
	}

	if (pwrseq->status_gpio && !pwrseq_quectel_is_on(pwrseq))
		return;

	if (pwrseq->vbus_cycled) {
		pwrseq_quectel_restart(pwrseq);
		return;
	}

	dev_warn(pwrseq->dev, "modem on but not on USB, cycling VBUS\n");
	if (pwrseq_quectel_set_vbus(pwrseq, false))
		return;
	msleep(VBUS_OFF_TIMEOUT_MS);
	if (pwrseq_quectel_set_vbus(pwrseq, true))
		return;

	pwrseq->vbus_cycled = true;
	queue_delayed_work(system_long_wq, &pwrseq->usb_check,
			   msecs_to_jiffies(USB_BACK_TIMEOUT_MS));
}

/*
 * The modem only enters sleep mode while its USB link is suspended or
 * disconnected. In Standby the USB PHY loses power and cannot hold the link
 * suspended, so cut VBUS before suspend to make the modem see a disconnect.
 */
static int pwrseq_quectel_pm_notify(struct notifier_block *nb,
				    unsigned long action, void *data)
{
	struct pwrseq_quectel *pwrseq =
		container_of(nb, struct pwrseq_quectel, pm_nb);
	bool on_usb;

	switch (action) {
	case PM_SUSPEND_PREPARE:
		cancel_delayed_work_sync(&pwrseq->usb_check);
		if (pwrseq->vbus_off)
			break;
		reinit_completion(&pwrseq->left_usb);
		on_usb = pwrseq_quectel_on_usb();
		if (pwrseq_quectel_set_vbus(pwrseq, false))
			break;
		if (on_usb)
			pwrseq_quectel_wait_left_usb(pwrseq);
		break;
	case PM_POST_SUSPEND:
		if (!pwrseq->vbus_off)
			break;
		if (pwrseq_quectel_set_vbus(pwrseq, true))
			break;
		pwrseq->vbus_cycled = false;
		pwrseq->restarted = false;
		if (IS_ENABLED(CONFIG_USB))
			queue_delayed_work(system_long_wq, &pwrseq->usb_check,
					   msecs_to_jiffies(USB_BACK_TIMEOUT_MS));
		break;
	}

	return NOTIFY_OK;
}

static void pwrseq_quectel_vbus_release(void *data)
{
	struct pwrseq_quectel *pwrseq = data;

	unregister_pm_notifier(&pwrseq->pm_nb);
	cancel_delayed_work_sync(&pwrseq->usb_check);
	pwrseq_quectel_usb_unregister(pwrseq);
	if (!pwrseq->vbus_off)
		pwrseq_quectel_set_vbus(pwrseq, false);
	/* The next bind switches VBUS on and knows nothing of this cut */
	pwrseq_quectel_wait_vbus_off(pwrseq);
}

static int pwrseq_quectel_vbus_init(struct pwrseq_quectel *pwrseq)
{
	struct device *dev = pwrseq->dev;
	int ret;

	pwrseq->vbus = devm_regulator_get_optional(dev, "vbus");
	if (IS_ERR(pwrseq->vbus)) {
		ret = PTR_ERR(pwrseq->vbus);
		pwrseq->vbus = NULL;
		if (ret == -ENODEV)
			return 0;
		return dev_err_probe(dev, ret, "Could not get VBUS supply\n");
	}

	ret = regulator_enable(pwrseq->vbus);
	if (ret)
		return dev_err_probe(dev, ret, "Could not enable VBUS\n");

	init_completion(&pwrseq->left_usb);
	INIT_DELAYED_WORK(&pwrseq->usb_check, pwrseq_quectel_usb_check);
	pwrseq_quectel_usb_register(pwrseq);

	pwrseq->pm_nb.notifier_call = pwrseq_quectel_pm_notify;
	ret = register_pm_notifier(&pwrseq->pm_nb);
	if (ret) {
		pwrseq_quectel_usb_unregister(pwrseq);
		regulator_disable(pwrseq->vbus);
		return dev_err_probe(dev, ret, "Could not register PM notifier\n");
	}

	return devm_add_action_or_reset(dev, pwrseq_quectel_vbus_release,
					pwrseq);
}

static int pwrseq_quectel_probe(struct platform_device *pdev)
{
	const struct pwrseq_quectel_data *data = device_get_match_data(&pdev->dev);
	struct pwrseq_quectel *pwrseq;
	int ret;

	pwrseq = devm_kzalloc(&pdev->dev, sizeof(*pwrseq), GFP_KERNEL);
	if (!pwrseq)
		return -ENOMEM;

	pwrseq->dev = &pdev->dev;
	mutex_init(&pwrseq->lock);

	pwrseq->power_gpio =
		devm_gpiod_get_optional(&pdev->dev, "power", GPIOD_OUT_LOW);
	ret = PTR_ERR_OR_ZERO(pwrseq->power_gpio);
	if (ret) {
		if (ret != -EPROBE_DEFER)
			dev_err(&pdev->dev, "Could not get power GPIO\n");
		return ret;
	}

	pwrseq->reset_gpio =
		devm_gpiod_get_optional(&pdev->dev, "reset", GPIOD_OUT_LOW);
	ret = PTR_ERR_OR_ZERO(pwrseq->reset_gpio);
	if (ret) {
		if (ret != -EPROBE_DEFER)
			dev_err(&pdev->dev, "Could not get reset GPIO\n");
		return ret;
	}

	pwrseq->status_gpio =
		devm_gpiod_get_optional(&pdev->dev, "status", GPIOD_IN);
	if (IS_ERR(pwrseq->status_gpio))
		return dev_err_probe(&pdev->dev, PTR_ERR(pwrseq->status_gpio),
				     "Could not get status GPIO\n");

	pwrseq->power_on_pulse_ms = data->power_on_pulse_ms;
	pwrseq->power_off_pulse_ms = data->power_off_pulse_ms;
	pwrseq->reset_pulse_ms = data->reset_pulse_ms;
	pwrseq->power_down_ms = data->power_down_ms;
	device_property_read_u32(&pdev->dev, "power-on-pulse-ms",
				 &pwrseq->power_on_pulse_ms);
	device_property_read_u32(&pdev->dev, "power-off-pulse-ms",
				 &pwrseq->power_off_pulse_ms);
	device_property_read_u32(&pdev->dev, "reset-pulse-ms",
				 &pwrseq->reset_pulse_ms);

	ret = devm_delayed_work_autocancel(&pdev->dev, &pwrseq->power_watch,
					   pwrseq_quectel_power_watch);
	if (ret)
		return ret;

	ret = pwrseq_quectel_vbus_init(pwrseq);
	if (ret)
		return ret;

	if (pwrseq->power_gpio)
		pwrseq_quectel_ensure_on(pwrseq);

	platform_set_drvdata(pdev, pwrseq);

	return 0;
}

static void pwrseq_quectel_shutdown(struct platform_device *pdev)
{
	struct pwrseq_quectel *pwrseq = platform_get_drvdata(pdev);

	if (!pwrseq->power_gpio)
		return;

	cancel_delayed_work_sync(&pwrseq->power_watch);
	if (pwrseq->vbus)
		cancel_delayed_work_sync(&pwrseq->usb_check);

	guard(mutex)(&pwrseq->lock);

	pwrseq_quectel_power_off(pwrseq);
}

static const struct pwrseq_quectel_data ag35_data = {
	.power_on_pulse_ms = 500,
	.power_off_pulse_ms = 650,
	.reset_pulse_ms = 460,
	.power_down_ms = 30000,
};

static const struct pwrseq_quectel_data eg915k_data = {
	.power_on_pulse_ms = 700,
	.power_off_pulse_ms = 650,
	.reset_pulse_ms = 300,
	.power_down_ms = 11000,
};

static const struct pwrseq_quectel_data eg915n_data = {
	.power_on_pulse_ms = 500,
	.power_off_pulse_ms = 650,
	.reset_pulse_ms = 300,
	.power_down_ms = 15000,
};

static const struct of_device_id pwrseq_quectel_of_match[] = {
	{ .compatible = "quectel,ag35-pwrseq", .data = &ag35_data },
	{ .compatible = "quectel,eg915k-pwrseq", .data = &eg915k_data },
	{ .compatible = "quectel,eg915n-pwrseq", .data = &eg915n_data },
	{ }
};
MODULE_DEVICE_TABLE(of, pwrseq_quectel_of_match);

static struct platform_driver pwrseq_quectel_driver = {
	.probe = pwrseq_quectel_probe,
	.shutdown = pwrseq_quectel_shutdown,
	.driver = {
		.name = "pwrseq-quectel",
		.of_match_table = pwrseq_quectel_of_match,
		.dev_groups = pwrseq_quectel_groups,
	},
};
module_platform_driver(pwrseq_quectel_driver);

MODULE_AUTHOR("Victor Bertin <victor.bertin@b-on.com>");
MODULE_DESCRIPTION("Quectel Modems GPIO Power sequences");
MODULE_LICENSE("GPL");
