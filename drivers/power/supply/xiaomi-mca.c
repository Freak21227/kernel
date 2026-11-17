// SPDX-License-Identifier: GPL-2.0-only
/*
 * Xiaomi "MCA" charger property transport over pmic-glink
 *
 * Xiaomi firmware on recent Snapdragon phones and tablets does not implement
 * the Qualcomm battery manager service.  It exposes the charger, the USB-C
 * input and the PD state as a flat property space instead, on the same
 * pmic-glink owner (0x800a), with a request/response format of its own:
 *
 *   request  { owner, type = 1, opcode (1 = read, 2 = write), property, seq,
 *              data[256] }
 *   response { owner, type = 1, opcode, property, retcode, seq, data[256] }
 *
 * Property ids are 32 bits wide; bits 31:16 select a class (0: charger and
 * battery, 1: wireless, 2: USB and PD).  Ids within a class move between
 * firmware releases, so this driver only uses the USB input class, whose ids
 * have stayed the same.  The same id space holds ship mode and shutdown, so
 * the only property ever written is the charge current, through an
 * allow-list, and only when asked for with the charge_current_ma parameter.
 *
 * It reports the USB input (presence from the bus voltage, bus current,
 * input current limit and the charger type detected by the firmware).  The
 * battery itself is read from its fuel gauge.
 *
 * Without a charge current set, the firmware charges at about 1.5 A from any
 * source.  With charge_current_ma it is raised while a source is attached
 * and the battery is between 15 and 40 degC (500 mA outside), and set back
 * to 1.5 A on detach and unbind.  The property reads back as 0 whatever was
 * written, and writing 0 does not restore the firmware default but drops
 * the current to its minimum, so the default is written explicitly.
 *
 * Based on piano_mca.c by bluseliu50 (github.com/blu-sharky/linux-piano,
 * Xiaomi Pad 8 Pro).
 */

#include <linux/auxiliary_bus.h>
#include <linux/completion.h>
#include <linux/debugfs.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/power_supply.h>
#include <linux/soc/qcom/pdr.h>
#include <linux/soc/qcom/pmic_glink.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#define MCA_DATA_LEN		256
#define MCA_OP_READ		1
#define MCA_OP_WRITE		2
#define MCA_TIMEOUT_MS		1000
#define MCA_POLL_MS		3000

/* USB input class; the same ids on every firmware seen so far */
#define MCA_PROP_BUS_VOLT	0x20002	/* uV */
#define MCA_PROP_BUS_CURR	0x20004	/* uA */
#define MCA_PROP_REAL_TYPE	0x2000c	/* enum mca_real_type */

/* Charger class; stable as well */
#define MCA_PROP_FCC		0x2005	/* charge current, mA */
#define MCA_PROP_ICL		0x2008	/* input current limit, mA */

/* Charge current: the stock buck strategy uses 3000 mA for PD sources */
#define MCA_FCC_MIN_MA		500
#define MCA_FCC_MAX_MA		3000
#define MCA_FCC_SAFE_MA		500	/* outside the temperature window */
#define MCA_FCC_DEFAULT_MA	1500	/* what the firmware charges at untouched */
#define MCA_FCC_TEMP_MIN	150	/* deci-degC */
#define MCA_FCC_TEMP_MAX	400

static unsigned int charge_current_ma;
module_param(charge_current_ma, uint, 0644);
MODULE_PARM_DESC(charge_current_ma,
		 "Charge current with a source attached, mA (500-3000; 0: leave it to the firmware)");

static char *battery = "bq27z561-0";
module_param(battery, charp, 0444);
MODULE_PARM_DESC(battery, "Power supply that reports the battery temperature");

/* VBUS above this means a source is attached (USB default is 5 V) */
#define MCA_VBUS_ONLINE_UV	4000000

/* Charger types as named by the stock "real_type" table */
enum mca_real_type {
	MCA_TYPE_UNKNOWN,
	MCA_TYPE_SDP,
	MCA_TYPE_CDP,
	MCA_TYPE_DCP,
	MCA_TYPE_FLOAT,
	MCA_TYPE_HVDCP,
	MCA_TYPE_HVDCP_3,
	MCA_TYPE_HVDCP_3_B,
	MCA_TYPE_HVDCP_3P5,
	MCA_TYPE_C,
	MCA_TYPE_PD,
	MCA_TYPE_PD_VERIFY,
	MCA_TYPE_PD_PPS,
	MCA_TYPE_ACA = 14,
	MCA_TYPE_DCP_B,
	MCA_TYPE_MAX = 20,
};

static const char * const mca_real_type_names[MCA_TYPE_MAX] = {
	[MCA_TYPE_UNKNOWN]	= "Unknown",
	[MCA_TYPE_SDP]		= "SDP",
	[MCA_TYPE_CDP]		= "CDP",
	[MCA_TYPE_DCP]		= "DCP",
	[MCA_TYPE_FLOAT]	= "USB_FLOAT",
	[MCA_TYPE_HVDCP]	= "HVDCP",
	[MCA_TYPE_HVDCP_3]	= "HVDCP_3",
	[MCA_TYPE_HVDCP_3_B]	= "HVDCP_3_B",
	[MCA_TYPE_HVDCP_3P5]	= "HVDCP_3P5",
	[MCA_TYPE_C]		= "C",
	[MCA_TYPE_PD]		= "PD",
	[MCA_TYPE_PD_VERIFY]	= "PD_PPS",
	[MCA_TYPE_PD_PPS]	= "PD_PPS",
	[MCA_TYPE_ACA]		= "ACA",
	[MCA_TYPE_DCP_B]	= "DCP",
	[17]			= "BPP",
	[18]			= "EPP",
	[19]			= "HPP",
};

struct mca_req {
	__le32 owner;
	__le32 type;
	__le32 opcode;
	__le32 property;
	__le32 seq;
	u8 data[MCA_DATA_LEN];
} __packed;

struct mca_resp {
	__le32 owner;
	__le32 type;
	__le32 opcode;
	__le32 property;
	__le32 retcode;
	__le32 seq;
	u8 data[MCA_DATA_LEN];
} __packed;

struct xiaomi_mca {
	struct device *dev;
	struct pmic_glink_client *client;
	/* serializes requests: one outstanding at a time */
	struct mutex lock;
	struct completion ack;
	u32 seq;
	bool service_up;
	int retcode;
	u8 data[MCA_DATA_LEN];

	struct power_supply *usb;
	struct delayed_work poll;
	bool online;
	int vbus_uv;
	int ibus_ua;
	int icl_ma;
	u32 real_type;

	u32 fcc_set;		/* last value written, 0 if none */
	struct power_supply *bat;

	struct dentry *dbg;
	u32 dbg_prop;
	int dbg_ret;
	u8 dbg_data[MCA_DATA_LEN];
};

static void xiaomi_mca_callback(const void *data, size_t len, void *priv)
{
	struct xiaomi_mca *mca = priv;
	const struct mca_resp *resp = data;

	if (len >= offsetofend(struct mca_resp, property) &&
	    le32_to_cpu(resp->type) == PMIC_GLINK_NOTIFY) {
		dev_dbg(mca->dev, "notify %#x len %zu\n",
			le32_to_cpu(resp->property), len);
		mod_delayed_work(system_dfl_wq, &mca->poll, 0);
		return;
	}

	if (len != sizeof(*resp)) {
		dev_warn(mca->dev, "unexpected response length %zu\n", len);
		return;
	}

	if (le32_to_cpu(resp->seq) != mca->seq) {
		dev_dbg(mca->dev, "stale response seq %u != %u\n",
			le32_to_cpu(resp->seq), mca->seq);
		return;
	}

	mca->retcode = le32_to_cpu(resp->retcode);
	if (!mca->retcode)
		memcpy(mca->data, resp->data, MCA_DATA_LEN);
	complete(&mca->ack);
}

static void xiaomi_mca_pdr_notify(void *priv, int state)
{
	struct xiaomi_mca *mca = priv;

	mca->service_up = state == SERVREG_SERVICE_STATE_UP;
	/* A restarted firmware is back on its own charge current */
	if (!mca->service_up)
		mca->fcc_set = 0;
	mod_delayed_work(system_dfl_wq, &mca->poll, 0);
}

/*
 * One request/response exchange.  A read copies up to MCA_DATA_LEN bytes of
 * the reply to @buf; a write sends @len bytes of @buf.
 */
static int xiaomi_mca_xfer(struct xiaomi_mca *mca, u32 opcode, u32 prop,
			   void *buf, size_t len)
{
	struct mca_req req = {
		.owner = cpu_to_le32(PMIC_GLINK_OWNER_BATTMGR),
		.type = cpu_to_le32(PMIC_GLINK_REQ_RESP),
		.opcode = cpu_to_le32(opcode),
		.property = cpu_to_le32(prop),
	};
	int ret;

	if (len > MCA_DATA_LEN)
		return -EINVAL;
	if (opcode == MCA_OP_WRITE)
		memcpy(req.data, buf, len);

	guard(mutex)(&mca->lock);

	if (!mca->service_up)
		return -ENODEV;

	req.seq = cpu_to_le32(++mca->seq);
	reinit_completion(&mca->ack);
	mca->retcode = -ETIMEDOUT;

	ret = pmic_glink_send(mca->client, &req, sizeof(req));
	if (ret < 0)
		return ret;

	if (!wait_for_completion_timeout(&mca->ack,
					 msecs_to_jiffies(MCA_TIMEOUT_MS)))
		return -ETIMEDOUT;

	if (mca->retcode)
		return -EIO;

	if (opcode == MCA_OP_READ)
		memcpy(buf, mca->data, len);
	return 0;
}

/* Read a property; up to MCA_DATA_LEN bytes of the reply are copied to @buf */
static int xiaomi_mca_read(struct xiaomi_mca *mca, u32 prop, void *buf, size_t len)
{
	return xiaomi_mca_xfer(mca, MCA_OP_READ, prop, buf, len);
}

/*
 * The only write path. Anything but the charge current within its range is
 * refused.
 */
static int xiaomi_mca_write_u32(struct xiaomi_mca *mca, u32 prop, u32 val)
{
	__le32 raw = cpu_to_le32(val);

	switch (prop) {
	case MCA_PROP_FCC:
		if (val >= MCA_FCC_MIN_MA && val <= MCA_FCC_MAX_MA)
			break;
		fallthrough;
	default:
		dev_warn(mca->dev, "refusing to write %u to %#x\n", val, prop);
		return -EPERM;
	}

	return xiaomi_mca_xfer(mca, MCA_OP_WRITE, prop, &raw, sizeof(raw));
}

static int xiaomi_mca_read_u32(struct xiaomi_mca *mca, u32 prop, u32 *val)
{
	__le32 raw;
	int ret;

	ret = xiaomi_mca_read(mca, prop, &raw, sizeof(raw));
	if (!ret)
		*val = le32_to_cpu(raw);

	return ret;
}

static void xiaomi_mca_restore_fcc(struct xiaomi_mca *mca)
{
	if (!mca->fcc_set)
		return;

	if (!xiaomi_mca_write_u32(mca, MCA_PROP_FCC, MCA_FCC_DEFAULT_MA)) {
		dev_info(mca->dev, "charge current back to %u mA\n",
			 MCA_FCC_DEFAULT_MA);
		mca->fcc_set = 0;
	}
}

/* Battery temperature in deci-degC from the fuel gauge, or -ENODEV */
static int xiaomi_mca_battery_temp(struct xiaomi_mca *mca, int *temp)
{
	union power_supply_propval val;
	int ret;

	if (!mca->bat) {
		mca->bat = power_supply_get_by_name(battery);
		if (!mca->bat)
			return -ENODEV;
	}

	ret = power_supply_get_property(mca->bat, POWER_SUPPLY_PROP_TEMP, &val);
	if (ret)
		return ret;

	*temp = val.intval;
	return 0;
}

static void xiaomi_mca_apply_fcc(struct xiaomi_mca *mca)
{
	unsigned int want = READ_ONCE(charge_current_ma);
	u32 target;
	int temp;

	if (!want) {
		xiaomi_mca_restore_fcc(mca);
		return;
	}

	target = clamp(want, MCA_FCC_MIN_MA, MCA_FCC_MAX_MA);
	if (xiaomi_mca_battery_temp(mca, &temp) ||
	    temp < MCA_FCC_TEMP_MIN || temp > MCA_FCC_TEMP_MAX)
		target = MCA_FCC_SAFE_MA;

	if (target == mca->fcc_set)
		return;

	if (!xiaomi_mca_write_u32(mca, MCA_PROP_FCC, target)) {
		dev_info(mca->dev, "charge current set to %u mA\n", target);
		mca->fcc_set = target;
	}
}

/* pmic_glink calls back under its client spinlock: requests go from a work */
static void xiaomi_mca_poll(struct work_struct *work)
{
	struct xiaomi_mca *mca = container_of(work, struct xiaomi_mca, poll.work);
	u32 vbus = 0, ibus = 0, icl = 0, real_type = MCA_TYPE_UNKNOWN;
	bool online, changed;

	if (!mca->service_up)
		return;

	if (xiaomi_mca_read_u32(mca, MCA_PROP_BUS_VOLT, &vbus))
		goto out;
	online = vbus >= MCA_VBUS_ONLINE_UV;

	/* The rest only means something with a source attached */
	if (online) {
		xiaomi_mca_read_u32(mca, MCA_PROP_BUS_CURR, &ibus);
		xiaomi_mca_read_u32(mca, MCA_PROP_ICL, &icl);
		xiaomi_mca_read_u32(mca, MCA_PROP_REAL_TYPE, &real_type);
	}

	changed = online != mca->online || real_type != mca->real_type;
	mca->online = online;
	mca->vbus_uv = vbus;
	mca->ibus_ua = online ? ibus : 0;
	mca->icl_ma = online ? icl : 0;
	mca->real_type = online ? real_type : MCA_TYPE_UNKNOWN;

	if (online)
		xiaomi_mca_apply_fcc(mca);
	else
		xiaomi_mca_restore_fcc(mca);

	if (changed)
		power_supply_changed(mca->usb);
out:
	queue_delayed_work(system_dfl_wq, &mca->poll,
			   msecs_to_jiffies(MCA_POLL_MS));
}

static enum power_supply_usb_type xiaomi_mca_usb_type(u32 real_type)
{
	switch (real_type) {
	case MCA_TYPE_SDP:
		return POWER_SUPPLY_USB_TYPE_SDP;
	case MCA_TYPE_CDP:
		return POWER_SUPPLY_USB_TYPE_CDP;
	/* QC adapters are DCPs that can be asked for a higher voltage */
	case MCA_TYPE_DCP:
	case MCA_TYPE_DCP_B:
	case MCA_TYPE_HVDCP:
	case MCA_TYPE_HVDCP_3:
	case MCA_TYPE_HVDCP_3_B:
	case MCA_TYPE_HVDCP_3P5:
		return POWER_SUPPLY_USB_TYPE_DCP;
	case MCA_TYPE_ACA:
		return POWER_SUPPLY_USB_TYPE_ACA;
	case MCA_TYPE_C:
		return POWER_SUPPLY_USB_TYPE_C;
	case MCA_TYPE_PD:
		return POWER_SUPPLY_USB_TYPE_PD;
	case MCA_TYPE_PD_VERIFY:
	case MCA_TYPE_PD_PPS:
		return POWER_SUPPLY_USB_TYPE_PD_PPS;
	default:
		return POWER_SUPPLY_USB_TYPE_UNKNOWN;
	}
}

static int xiaomi_mca_usb_get_property(struct power_supply *psy,
				       enum power_supply_property psp,
				       union power_supply_propval *val)
{
	struct xiaomi_mca *mca = power_supply_get_drvdata(psy);

	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = mca->online;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = mca->online ? mca->vbus_uv : 0;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		val->intval = mca->ibus_ua;
		break;
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		val->intval = mca->icl_ma * 1000;
		break;
	case POWER_SUPPLY_PROP_USB_TYPE:
		val->intval = xiaomi_mca_usb_type(mca->real_type);
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static const enum power_supply_property xiaomi_mca_usb_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
	POWER_SUPPLY_PROP_USB_TYPE,
};

static const struct power_supply_desc xiaomi_mca_usb_desc = {
	.name = "xiaomi-mca-usb",
	.type = POWER_SUPPLY_TYPE_USB,
	.usb_types = BIT(POWER_SUPPLY_USB_TYPE_UNKNOWN) |
		     BIT(POWER_SUPPLY_USB_TYPE_SDP) |
		     BIT(POWER_SUPPLY_USB_TYPE_DCP) |
		     BIT(POWER_SUPPLY_USB_TYPE_CDP) |
		     BIT(POWER_SUPPLY_USB_TYPE_ACA) |
		     BIT(POWER_SUPPLY_USB_TYPE_C) |
		     BIT(POWER_SUPPLY_USB_TYPE_PD) |
		     BIT(POWER_SUPPLY_USB_TYPE_PD_PPS),
	.properties = xiaomi_mca_usb_props,
	.num_properties = ARRAY_SIZE(xiaomi_mca_usb_props),
	.get_property = xiaomi_mca_usb_get_property,
};

/* The firmware's own name of the charger type, finer than usb_type */
static ssize_t charger_type_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct xiaomi_mca *mca = power_supply_get_drvdata(to_power_supply(dev));
	u32 type = mca->online ? mca->real_type : MCA_TYPE_UNKNOWN;

	if (type >= MCA_TYPE_MAX || !mca_real_type_names[type])
		return sysfs_emit(buf, "Unknown (%u)\n", type);

	return sysfs_emit(buf, "%s\n", mca_real_type_names[type]);
}
static DEVICE_ATTR_RO(charger_type);

static struct attribute *xiaomi_mca_usb_attrs[] = {
	&dev_attr_charger_type.attr,
	NULL,
};
ATTRIBUTE_GROUPS(xiaomi_mca_usb);

/*
 * debugfs, for mapping the property ids of a firmware release: write an id
 * to "prop", read the raw reply from "data".  Reads only.
 */
static ssize_t xiaomi_mca_dbg_prop_write(struct file *file,
					 const char __user *ubuf,
					 size_t count, loff_t *ppos)
{
	struct xiaomi_mca *mca = file->private_data;
	u32 prop;
	int ret;

	ret = kstrtou32_from_user(ubuf, count, 0, &prop);
	if (ret)
		return ret;

	mca->dbg_prop = prop;
	mca->dbg_ret = xiaomi_mca_read(mca, prop, mca->dbg_data, MCA_DATA_LEN);
	return count;
}

static ssize_t xiaomi_mca_dbg_data_read(struct file *file, char __user *ubuf,
					size_t count, loff_t *ppos)
{
	struct xiaomi_mca *mca = file->private_data;
	char line[48 + 2 * 32];
	int n;

	n = scnprintf(line, sizeof(line), "prop=%#x ret=%d data=%*phN\n",
		      mca->dbg_prop, mca->dbg_ret, 32, mca->dbg_data);
	return simple_read_from_buffer(ubuf, count, ppos, line, n);
}

static const struct file_operations xiaomi_mca_dbg_prop_fops = {
	.open = simple_open,
	.write = xiaomi_mca_dbg_prop_write,
};

static const struct file_operations xiaomi_mca_dbg_data_fops = {
	.open = simple_open,
	.read = xiaomi_mca_dbg_data_read,
};

static void xiaomi_mca_dbg_remove(void *data)
{
	debugfs_remove_recursive(data);
}

static void xiaomi_mca_stop(void *data)
{
	struct xiaomi_mca *mca = data;

	/* the glink callbacks may still queue it until the client is freed */
	disable_delayed_work_sync(&mca->poll);

	if (mca->service_up)
		xiaomi_mca_restore_fcc(mca);

	if (mca->bat)
		power_supply_put(mca->bat);
}

static int xiaomi_mca_probe(struct auxiliary_device *adev,
			    const struct auxiliary_device_id *id)
{
	struct device *dev = &adev->dev;
	struct power_supply_config psy_cfg = {};
	struct xiaomi_mca *mca;
	int ret;

	mca = devm_kzalloc(dev, sizeof(*mca), GFP_KERNEL);
	if (!mca)
		return -ENOMEM;

	mca->dev = dev;
	mutex_init(&mca->lock);
	init_completion(&mca->ack);
	INIT_DELAYED_WORK(&mca->poll, xiaomi_mca_poll);

	/* Allocated first so it outlives the poll work on unbind */
	mca->client = devm_pmic_glink_client_alloc(dev, PMIC_GLINK_OWNER_BATTMGR,
						   xiaomi_mca_callback,
						   xiaomi_mca_pdr_notify, mca);
	if (IS_ERR(mca->client))
		return PTR_ERR(mca->client);

	psy_cfg.drv_data = mca;
	psy_cfg.attr_grp = xiaomi_mca_usb_groups;
	mca->usb = devm_power_supply_register(dev, &xiaomi_mca_usb_desc, &psy_cfg);
	if (IS_ERR(mca->usb))
		return PTR_ERR(mca->usb);

	ret = devm_add_action_or_reset(dev, xiaomi_mca_stop, mca);
	if (ret)
		return ret;

	mca->dbg = debugfs_create_dir("xiaomi_mca", NULL);
	debugfs_create_file("prop", 0200, mca->dbg, mca, &xiaomi_mca_dbg_prop_fops);
	debugfs_create_file("data", 0400, mca->dbg, mca, &xiaomi_mca_dbg_data_fops);
	ret = devm_add_action_or_reset(dev, xiaomi_mca_dbg_remove, mca->dbg);
	if (ret)
		return ret;

	pmic_glink_client_register(mca->client);

	return 0;
}

static const struct auxiliary_device_id xiaomi_mca_id_table[] = {
	{ .name = "pmic_glink.xiaomi-mca", },
	{},
};
MODULE_DEVICE_TABLE(auxiliary, xiaomi_mca_id_table);

static struct auxiliary_driver xiaomi_mca_driver = {
	.name = "xiaomi_mca",
	.probe = xiaomi_mca_probe,
	.id_table = xiaomi_mca_id_table,
};
module_auxiliary_driver(xiaomi_mca_driver);

MODULE_DESCRIPTION("Xiaomi MCA charger property transport over pmic-glink");
MODULE_LICENSE("GPL");
