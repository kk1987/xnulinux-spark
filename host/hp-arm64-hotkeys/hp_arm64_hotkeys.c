// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal ACPI WMI hotkey driver for HP Arm64 laptops (e.g. HP OmniBook X 14 N1X)
 * built without CONFIG_ACPI_WMI.
 *
 * Binds to the PNP0C14 device whose _WDG contains HP's WMI event GUID
 * (95F24279-4D7B-4334-9387-ACCDC67EF61C) and handles Notify(WMID, notify_id)
 * strictly via _WED(notify_id). Never invokes HPWMI_HOTKEY_QUERY (0x0C), which
 * maps to GBBV on this firmware and clears EC state.
 */
#include <linux/acpi.h>
#include <linux/input.h>
#include <linux/input/sparse-keymap.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/unaligned.h>

#define HP_WMI_EVENT_FLAG	0x08

/* 95F24279-4D7B-4334-9387-ACCDC67EF61C in little-endian ACPI _WDG binary form */
static const u8 hp_wmi_event_guid[16] = {
	0x79, 0x42, 0xf2, 0x95, 0x7b, 0x4d, 0x34, 0x43,
	0x93, 0x87, 0xac, 0xcd, 0xc6, 0x7e, 0xf6, 0x1c,
};

struct wdg_entry {
	u8 guid[16];
	union {
		u8 object_id[2];
		struct {
			u8 notify_id;
			u8 reserved;
		};
	};
	u8 instance_count;
	u8 flags;
} __packed;

#define HP_EVENT_CODE(evid, evda16)	(((u32)(evid) << 16) | ((u32)(evda16) & 0xffffu))

static const struct key_entry hp_arm64_keymap[] = {
	{ KE_KEY, HP_EVENT_CODE(0x04, 0x0270), { KEY_MICMUTE } },	/* F11 Mic Mute */
	{ KE_KEY, HP_EVENT_CODE(0x1d, 0x21a8), { KEY_PROG2 } },		/* F12 Programmable Key */
	{ KE_END, 0 }
};

struct hp_arm64_hotkeys {
	struct device *dev;
	acpi_handle handle;
	struct input_dev *input;
	struct mutex lock;
	u8 notify_id;
	bool ready;
	u32 last_evid;
	u32 last_evda;
	u64 last_ns;
};

static int hp_find_event_notify_id(acpi_handle handle, u8 *notify_id_out)
{
	struct acpi_buffer out = { ACPI_ALLOCATE_BUFFER, NULL };
	union acpi_object *obj;
	acpi_status status;
	size_t count, i;
	int ret = -ENODEV;

	status = acpi_evaluate_object(handle, "_WDG", NULL, &out);
	if (ACPI_FAILURE(status))
		return -ENODEV;

	obj = out.pointer;
	if (!obj || obj->type != ACPI_TYPE_BUFFER ||
	    obj->buffer.length < sizeof(struct wdg_entry))
		goto free_out;

	count = obj->buffer.length / sizeof(struct wdg_entry);
	for (i = 0; i < count; i++) {
		const struct wdg_entry *e =
			(const struct wdg_entry *)(obj->buffer.pointer + i * sizeof(*e));

		if ((e->flags & HP_WMI_EVENT_FLAG) &&
		    memcmp(e->guid, hp_wmi_event_guid, sizeof(hp_wmi_event_guid)) == 0) {
			*notify_id_out = e->notify_id;
			ret = 0;
			break;
		}
	}

free_out:
	kfree(out.pointer);
	return ret;
}

static int hp_eval_wed(acpi_handle handle, u8 notify_id, u32 *evid_out, u32 *evda_out)
{
	union acpi_object arg = { .integer = { .type = ACPI_TYPE_INTEGER, .value = notify_id } };
	struct acpi_object_list args = { .count = 1, .pointer = &arg };
	struct acpi_buffer out = { ACPI_ALLOCATE_BUFFER, NULL };
	union acpi_object *obj;
	acpi_status status;
	int ret = -EIO;

	status = acpi_evaluate_object(handle, "_WED", &args, &out);
	if (ACPI_FAILURE(status))
		return -EIO;

	obj = out.pointer;
	if (obj && obj->type == ACPI_TYPE_BUFFER && obj->buffer.length >= 8) {
		*evid_out = get_unaligned_le32(obj->buffer.pointer);
		*evda_out = get_unaligned_le32(obj->buffer.pointer + 4);
		ret = 0;
	}
	kfree(out.pointer);
	return ret;
}

static void hp_wmi_notify(acpi_handle handle, u32 event, void *data)
{
	struct hp_arm64_hotkeys *priv = data;
	u32 evid = 0, evda = 0, code;
	u64 now_ns;

	if (event != priv->notify_id)
		return;

	mutex_lock(&priv->lock);
	if (hp_eval_wed(handle, priv->notify_id, &evid, &evda) != 0)
		goto out_unlock;
	if (!priv->ready || evid == 0)
		goto out_unlock;

	/*
	 * Firmware's _WED re-emits Notify(WMID, 0x80) once (WEVI=1) whenever a
	 * second event landed in WEI1 before WEI0 was drained, causing the exact
	 * same (evid, evda) pair to arrive back-to-back within a couple ms.
	 */
	now_ns = ktime_get_ns();
	if (evid == priv->last_evid && evda == priv->last_evda &&
	    now_ns - priv->last_ns < 25000000ULL) {
		dev_dbg(priv->dev, "dedup WEVI repeat: evid=0x%x evda=0x%x\n", evid, evda);
		goto out_unlock;
	}
	priv->last_evid = evid;
	priv->last_evda = evda;
	priv->last_ns = now_ns;

	code = HP_EVENT_CODE(evid, evda);
	if (!sparse_keymap_report_event(priv->input, code, 1, true))
		dev_dbg(priv->dev, "unmapped WMI event: evid=0x%x evda=0x%x\n", evid, evda);

out_unlock:
	mutex_unlock(&priv->lock);
}

static int hp_arm64_hotkeys_probe(struct platform_device *pdev)
{
	struct hp_arm64_hotkeys *priv;
	acpi_handle handle = ACPI_HANDLE(&pdev->dev);
	acpi_status status;
	u8 notify_id = 0;
	u32 evid, evda;
	int i, ret;

	if (!handle)
		return -ENODEV;

	ret = hp_find_event_notify_id(handle, &notify_id);
	if (ret)
		return ret;

	priv = devm_kzalloc(&pdev->dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->dev = &pdev->dev;
	priv->handle = handle;
	priv->notify_id = notify_id;
	mutex_init(&priv->lock);

	priv->input = devm_input_allocate_device(&pdev->dev);
	if (!priv->input)
		return -ENOMEM;

	priv->input->name = "HP ARM64 WMI hotkeys";
	priv->input->phys = "hp-arm64-wmi/input0";
	priv->input->id.bustype = BUS_HOST;
	priv->input->dev.parent = &pdev->dev;

	ret = sparse_keymap_setup(priv->input, hp_arm64_keymap, NULL);
	if (ret)
		return ret;

	ret = input_register_device(priv->input);
	if (ret)
		return ret;

	platform_set_drvdata(pdev, priv);

	/* Drain any stale WEI0/WEI1 events queued before this driver loaded. */
	mutex_lock(&priv->lock);
	for (i = 0; i < 4; i++) {
		evid = 0;
		evda = 0;
		if (hp_eval_wed(handle, notify_id, &evid, &evda) != 0 || evid == 0)
			break;
		dev_dbg(&pdev->dev, "drained stale WMI event: evid=0x%x evda=0x%x\n", evid, evda);
	}
	priv->ready = true;
	mutex_unlock(&priv->lock);

	status = acpi_install_notify_handler(handle, ACPI_DEVICE_NOTIFY,
					     hp_wmi_notify, priv);
	if (ACPI_FAILURE(status))
		return -ENODEV;

	dev_info(&pdev->dev, "bound HP WMI event notify 0x%02x (F11 mic mute, F12 prog2)\n",
		 notify_id);
	return 0;
}

static void hp_arm64_hotkeys_remove(struct platform_device *pdev)
{
	struct hp_arm64_hotkeys *priv = platform_get_drvdata(pdev);

	if (priv)
		acpi_remove_notify_handler(priv->handle, ACPI_DEVICE_NOTIFY, hp_wmi_notify);
}

static const struct acpi_device_id hp_arm64_hotkeys_ids[] = {
	{ "PNP0C14", 0 },
	{ }
};
MODULE_DEVICE_TABLE(acpi, hp_arm64_hotkeys_ids);

static struct platform_driver hp_arm64_hotkeys_driver = {
	.probe = hp_arm64_hotkeys_probe,
	.remove = hp_arm64_hotkeys_remove,
	.driver = {
		.name = "hp-arm64-hotkeys",
		.acpi_match_table = hp_arm64_hotkeys_ids,
	},
};
module_platform_driver(hp_arm64_hotkeys_driver);

MODULE_AUTHOR("kk");
MODULE_DESCRIPTION("HP Arm64 WMI hotkey driver (F11 mic mute, F12 programmable key)");
MODULE_LICENSE("GPL");
