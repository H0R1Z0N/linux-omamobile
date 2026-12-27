// SPDX-License-Identifier: GPL-2.0-only
/*
 * Publish Motorola's "mmi_unit_info" SMEM item (134) that the stock Moto
 * modem firmware reads at boot. On stock Android the Motorola kernel fills it
 * from the bootloader's mmi,* /chosen values; lk2nd + mainline do not, so we
 * do it here. Layout: Motorola mmi_unit_info v3 (v2 fields are a prefix).
 * Device identifiers (serial, barcode) are left empty on purpose.
 * Must be loaded before the modem (qcom_q6v5_mss) boots.
 */
#include <linux/module.h>
#include <linux/soc/qcom/smem.h>
#include <linux/string.h>

#define MMI_SMEM_ID	134
#define MMI_SMEM_SIZE	1024

struct mmi_unit_info {
	u32 version;
	u32 system_rev;
	u32 system_serial_low;
	u32 system_serial_high;
	char machine[33];
	char barcode[65];
	char carrier[65];
	char baseband[97];
	char device[33];
	u32 radio;
	u32 powerup_reason;
	char radio_str[33];
};

static uint version = 3;
static uint system_rev = 0x8400;		/* ro.boot.hwrev on jeter (P4) */
static uint radio;				/* stock: kstrtouint(androidboot.radio "NA", 16) fails -> 0 */
static char *machine = "jeter";
static char *carrier = "retca";
static char *baseband = "msm";			/* androidboot.baseband */
static char *device = "jeter";
static char *radio_str = "NA";
static uint powerup_reason = 0x4000;		/* androidboot.powerup_reason on a normal boot */
static bool overwrite;
module_param(version, uint, 0444);
module_param(system_rev, uint, 0444);
module_param(radio, uint, 0444);
module_param(machine, charp, 0444);
module_param(carrier, charp, 0444);
module_param(baseband, charp, 0444);
module_param(device, charp, 0444);
module_param(radio_str, charp, 0444);
module_param(powerup_reason, uint, 0444);
module_param(overwrite, bool, 0444);
MODULE_PARM_DESC(overwrite, "replace an item that already has content");

static int __init mmi_unit_info_init(void)
{
	struct mmi_unit_info *mui;
	size_t size;
	int ret;

	BUILD_BUG_ON(sizeof(*mui) > MMI_SMEM_SIZE);

	ret = qcom_smem_alloc(QCOM_SMEM_HOST_ANY, MMI_SMEM_ID, MMI_SMEM_SIZE);
	if (ret == -EPROBE_DEFER)
		return ret;
	if (ret && ret != -EEXIST)
		return ret;

	mui = qcom_smem_get(QCOM_SMEM_HOST_ANY, MMI_SMEM_ID, &size);
	if (IS_ERR(mui))
		return PTR_ERR(mui);
	if (size < sizeof(*mui))
		return -EINVAL;

	if (ret == -EEXIST && mui->version && !overwrite) {
		pr_info("mmi_unit_info: item exists (size %zu): version %u rev 0x%x radio %u device '%.32s' radio_str '%.32s' carrier '%.64s'; left as is\n",
			size, mui->version, mui->system_rev, mui->radio,
			mui->device, mui->radio_str, mui->carrier);
		return 0;
	}

	memset(mui, 0, size);
	mui->version = version;
	mui->system_rev = system_rev;
	strscpy(mui->machine, machine, sizeof(mui->machine));
	strscpy(mui->carrier, carrier, sizeof(mui->carrier));
	strscpy(mui->baseband, baseband, sizeof(mui->baseband));
	strscpy(mui->device, device, sizeof(mui->device));
	mui->radio = radio;
	mui->powerup_reason = powerup_reason;
	strscpy(mui->radio_str, radio_str, sizeof(mui->radio_str));

	pr_info("mmi_unit_info: SMEM %d %s (size %zu): version %u rev 0x%x radio %u device '%s' radio_str '%s' carrier '%s'\n",
		MMI_SMEM_ID, ret == -EEXIST ? "rewritten" : "created", size,
		mui->version, mui->system_rev, mui->radio, mui->device,
		mui->radio_str, mui->carrier);
	return 0;
}
module_init(mmi_unit_info_init);

static void __exit mmi_unit_info_exit(void) { }
module_exit(mmi_unit_info_exit);

MODULE_DESCRIPTION("Motorola mmi_unit_info SMEM item for the stock modem");
MODULE_LICENSE("GPL");
