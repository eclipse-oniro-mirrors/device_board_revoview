/*
 * Copyright (c) 2026 SwanLink (Jiangsu) Technology Development Co., LTD.
 *
 * HDF is dual licensed: you can use it either under the terms of
 * the GPL, or the BSD license, at your option.
 * See the LICENSE file in the root of this repository for complete details.
 */

/*
 * P7885 UADM analog headset monitor.
 *
 * Polls P7885CodecHeadsetGetState() (codec ANA_STS0.INSERT_ALL) and reports the
 * jack state through the switch class device "h2w" (/sys/class/switch/h2w),
 * so AudioPnpServer drives the speaker/headset route switch. State "1" means
 * a 4-pole headset with mic is inserted, "0" means it is removed.
 */

#include <linux/device.h>
#include <linux/err.h>
#include <linux/jiffies.h>
#include <linux/kdev_t.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/suspend.h>
#include <linux/sysfs.h>
#include <linux/types.h>
#include <linux/workqueue.h>
#ifdef CONFIG_SWITCH
#include <linux/switch.h>
#endif

#include "audio_driver_log.h"
#include "hdf_base.h"
#include "hdf_device_desc.h"
#include "securec.h"

#define HDF_LOG_TAG analog_headset_monitor

/* 50 ms polling with 2-sample debounce reports a jack change within ~100 ms. */
#define HEADSET_MONITOR_POLL_MS   50U
#define HEADSET_DEBOUNCE_COUNT    2
#define HEADSET_MONITOR_SWITCH_NAME "h2w"
#define HEADSET_SWITCH_STATE_REMOVED 0
#define HEADSET_SWITCH_STATE_HEADSET 1

/*
 * Symbol exported by p7885_uadm_codec.c. It keeps the codec detection
 * front-end powered and returns ANA_STS0.INSERT_ALL. Both drivers are built
 * from the same CONFIG_DRIVERS_HDF_AUDIO_UADM_P7885 object group, so the
 * symbol is resolved at link time and has no probe-order dependency.
 */
extern int32_t P7885CodecHeadsetGetState(bool *inserted);

struct P7885HeadsetMonitor {
#ifdef CONFIG_SWITCH
    struct switch_dev switchDev;
#else
    struct class *switchClass;
    struct device *switchDev;
#endif
    bool switchRegistered;
    struct delayed_work pollWork;
    struct notifier_block pmNotifier;
    bool pollActive;
    bool suspended;
    bool lastInserted;
    int32_t debounce;
    int32_t state;
};

static struct P7885HeadsetMonitor g_hsMon;

#ifndef CONFIG_SWITCH
static ssize_t HeadsetMonitorStateShow(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)dev;
    (void)attr;
    return sysfs_emit(buf, "%d\n", g_hsMon.state);
}

static ssize_t HeadsetMonitorNameShow(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)dev;
    (void)attr;
    return sysfs_emit(buf, "%s\n", HEADSET_MONITOR_SWITCH_NAME);
}

static DEVICE_ATTR(name, 0444, HeadsetMonitorNameShow, NULL);
static DEVICE_ATTR(state, 0444, HeadsetMonitorStateShow, NULL);

static struct attribute *g_hsMonitorAttrs[] = {
    &dev_attr_name.attr,
    &dev_attr_state.attr,
    NULL,
};

static const struct attribute_group g_hsMonitorGroup = {
    .attrs = g_hsMonitorAttrs,
};

static const struct attribute_group *g_hsMonitorGroups[] = {
    &g_hsMonitorGroup,
    NULL,
};
#endif /* !CONFIG_SWITCH */

/*
 * Report the current jack state through the switch class uevent channel.
 * Parameter inserted indicates whether a 4-pole headset was detected.
 */
static void HeadsetMonitorReport(bool inserted)
{
#ifndef CONFIG_SWITCH
    char nameBuf[32] = {0};
    char stateBuf[32] = {0};
    char *envp[3];
#endif

    if (!g_hsMon.switchRegistered) {
        AUDIO_DEVICE_LOG_ERR("switch device is not registered.");
        return;
    }

    g_hsMon.state = inserted ? HEADSET_SWITCH_STATE_HEADSET : HEADSET_SWITCH_STATE_REMOVED;
#ifdef CONFIG_SWITCH
    /* Standard switch class reports SWITCH_NAME/SWITCH_STATE uevents itself. */
    if (switch_set_state(&g_hsMon.switchDev, g_hsMon.state) != 0) {
        AUDIO_DEVICE_LOG_ERR("switch_set_state failed.");
        return;
    }
#else
    (void)snprintf_s(nameBuf, sizeof(nameBuf), sizeof(nameBuf) - 1, "SWITCH_NAME=%s",
        HEADSET_MONITOR_SWITCH_NAME);
    (void)snprintf_s(stateBuf, sizeof(stateBuf), sizeof(stateBuf) - 1, "SWITCH_STATE=%d", g_hsMon.state);
    envp[0] = nameBuf;
    envp[1] = stateBuf;
    envp[2] = NULL;
    if (kobject_uevent_env(&g_hsMon.switchDev->kobj, KOBJ_CHANGE, envp) != 0) {
        AUDIO_DEVICE_LOG_ERR("kobject_uevent_env failed.");
        return;
    }
#endif
    AUDIO_DEVICE_LOG_INFO("headset %s, switch state %d.", inserted ? "inserted" : "removed", g_hsMon.state);
}

/*
 * Poll the codec jack state, debounce two consecutive identical samples and
 * reschedule the delayed work while the monitor is active.
 */
static void HeadsetMonitorPollWork(struct work_struct *work)
{
    bool inserted = false;

    (void)work;

    if (P7885CodecHeadsetGetState(&inserted) == HDF_SUCCESS) {
        if (inserted != g_hsMon.lastInserted) {
            /* Debounce: two consecutive identical samples before reporting. */
            g_hsMon.debounce++;
            if (g_hsMon.debounce >= HEADSET_DEBOUNCE_COUNT) {
                g_hsMon.lastInserted = inserted;
                g_hsMon.debounce = 0;
                HeadsetMonitorReport(inserted);
            }
        } else {
            g_hsMon.debounce = 0;
        }
    }

    if (g_hsMon.pollActive && !g_hsMon.suspended) {
        schedule_delayed_work(&g_hsMon.pollWork,
            msecs_to_jiffies(HEADSET_MONITOR_POLL_MS));
    }
}

/*
 * Create /sys/class/switch/h2w with name and state attributes. When the
 * kernel has the standard switch class (CONFIG_SWITCH) register through it so
 * audio_host does not collide with an existing "switch" class. The p7885
 * kernel patch does not carry the switch subsystem, so the fallback below
 * creates the same sysfs path and uevent format expected by AudioPnpServer.
 */
static int32_t HeadsetMonitorCreateSwitch(void)
{
#ifdef CONFIG_SWITCH
    int32_t ret;

    g_hsMon.switchDev.name = HEADSET_MONITOR_SWITCH_NAME;
    ret = switch_dev_register(&g_hsMon.switchDev);
    if (ret < 0) {
        AUDIO_DEVICE_LOG_ERR("switch_dev_register failed, ret=%d.", ret);
        return HDF_FAILURE;
    }
#else
    struct class *switchClass = NULL;
    struct device *switchDev = NULL;

    switchClass = class_create("switch");
    if (IS_ERR(switchClass)) {
        AUDIO_DEVICE_LOG_ERR("class_create switch failed, ret=%ld.", PTR_ERR(switchClass));
        return HDF_FAILURE;
    }

    switchDev = device_create_with_groups(switchClass, NULL, MKDEV(0, 0), NULL,
        g_hsMonitorGroups, "%s", HEADSET_MONITOR_SWITCH_NAME);
    if (IS_ERR(switchDev)) {
        AUDIO_DEVICE_LOG_ERR("device_create_with_groups failed, ret=%ld.", PTR_ERR(switchDev));
        class_destroy(switchClass);
        return HDF_FAILURE;
    }

    g_hsMon.switchClass = switchClass;
    g_hsMon.switchDev = switchDev;
#endif
    g_hsMon.switchRegistered = true;
    g_hsMon.state = HEADSET_SWITCH_STATE_REMOVED;
    return HDF_SUCCESS;
}

/*
 * Unregister the switch device and release the class resources.
 */
static void HeadsetMonitorDestroySwitch(void)
{
    if (!g_hsMon.switchRegistered) {
        return;
    }
#ifdef CONFIG_SWITCH
    switch_dev_unregister(&g_hsMon.switchDev);
#else
    if (g_hsMon.switchDev != NULL) {
        device_unregister(g_hsMon.switchDev);
        g_hsMon.switchDev = NULL;
    }
    if (g_hsMon.switchClass != NULL) {
        class_destroy(g_hsMon.switchClass);
        g_hsMon.switchClass = NULL;
    }
#endif
    g_hsMon.switchRegistered = false;
}

/*
 * Start periodic headset state polling if it is not already active.
 */
static int32_t HeadsetMonitorStart(void)
{
    if (g_hsMon.pollActive) {
        return HDF_SUCCESS;
    }
    g_hsMon.pollActive = true;
    schedule_delayed_work(&g_hsMon.pollWork,
        msecs_to_jiffies(HEADSET_MONITOR_POLL_MS));
    return HDF_SUCCESS;
}

/*
 * Stop periodic polling and wait for the delayed work to finish.
 */
static void HeadsetMonitorStop(void)
{
    g_hsMon.pollActive = false;
    cancel_delayed_work_sync(&g_hsMon.pollWork);
}

/*
 * Stop the 50ms polling before system suspend and resume it after wakeup.
 * The jack state is re-sampled after resume so a change during suspend is
 * reported to AudioPnpServer.
 */
static int32_t HeadsetMonitorPmNotify(struct notifier_block *nb, unsigned long action, void *data)
{
    (void)nb;
    (void)data;

    if (action == PM_SUSPEND_PREPARE || action == PM_HIBERNATION_PREPARE) {
        if (!g_hsMon.suspended) {
            g_hsMon.suspended = true;
            HeadsetMonitorStop();
        }
    } else if (action == PM_POST_SUSPEND || action == PM_POST_HIBERNATION) {
        if (g_hsMon.suspended) {
            g_hsMon.suspended = false;
            (void)HeadsetMonitorStart();
        }
    }
    return NOTIFY_DONE;
}

/*
 * HDF bind callback, no private service binding is required.
 */
static int32_t HeadsetMonitorBind(struct HdfDeviceObject *device)
{
    (void)device;
    return HDF_SUCCESS;
}

/*
 * HDF init callback: create the switch device and start polling.
 */
static int32_t HeadsetMonitorInit(struct HdfDeviceObject *device)
{
    int32_t ret;

    (void)device;
    AUDIO_DEVICE_LOG_INFO("enter.");

    INIT_DELAYED_WORK(&g_hsMon.pollWork, HeadsetMonitorPollWork);
    g_hsMon.pollActive = false;
    g_hsMon.suspended = false;
    g_hsMon.switchRegistered = false;
    g_hsMon.lastInserted = false;
    g_hsMon.debounce = 0;
    g_hsMon.state = HEADSET_SWITCH_STATE_REMOVED;

    ret = HeadsetMonitorCreateSwitch();
    if (ret != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("create switch device failed, ret=%d.", ret);
        return ret;
    }

    g_hsMon.pmNotifier.notifier_call = HeadsetMonitorPmNotify;
    ret = register_pm_notifier(&g_hsMon.pmNotifier);
    if (ret != 0) {
        AUDIO_DEVICE_LOG_ERR("register_pm_notifier failed, ret=%d.", ret);
        HeadsetMonitorDestroySwitch();
        return HDF_FAILURE;
    }

    ret = HeadsetMonitorStart();
    if (ret != HDF_SUCCESS) {
        AUDIO_DEVICE_LOG_ERR("start monitor failed, ret=%d.", ret);
        (void)unregister_pm_notifier(&g_hsMon.pmNotifier);
        HeadsetMonitorDestroySwitch();
        return ret;
    }

    AUDIO_DEVICE_LOG_INFO("done.");
    return HDF_SUCCESS;
}

/*
 * HDF release callback: stop polling and destroy the switch device.
 */
static void HeadsetMonitorRelease(struct HdfDeviceObject *device)
{
    (void)device;
    (void)unregister_pm_notifier(&g_hsMon.pmNotifier);
    HeadsetMonitorStop();
    HeadsetMonitorDestroySwitch();
    AUDIO_DEVICE_LOG_INFO("released.");
}

struct HdfDriverEntry g_p7885HeadsetMonitorEntry = {
    .moduleVersion = 1,
    .moduleName = "P7885_HEADSET_MONITOR",
    .Bind = HeadsetMonitorBind,
    .Init = HeadsetMonitorInit,
    .Release = HeadsetMonitorRelease,
};
HDF_INIT(g_p7885HeadsetMonitorEntry);
