// SPDX-License-Identifier: GPL-2.0-only
/*
 * Driver for the NXP TFA9865 mono class-D speaker amplifier
 *
 * The TFA9865 has no DSP of its own, speaker protection (if any) is done by
 * the host. Register definitions and the initialization sequence are taken
 * from the NXP tfa98xx kernel driver:
 * Copyright (C) 2014-2020 NXP Semiconductors, All Rights Reserved.
 *
 * Copyright (c) 2026 Venkat Yadlapati <venkat.yadlapati@yahoo.com>
 */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/unaligned.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#define TFA9865_SYS_CTRL0		0x00
#define TFA9865_SYS_CTRL0_PWDN		0	/* power down */
#define TFA9865_SYS_CTRL0_I2CR		BIT(1)	/* register reset, self clearing */
#define TFA9865_SYS_CTRL0_AMPE		3	/* enable amplifier */
#define TFA9865_SYS_CTRL0_DCA		4	/* enable boost converter */
#define TFA9865_SYS_CTRL1		0x01
#define TFA9865_SYS_CTRL1_MANSCONF	BIT(2)	/* I2C configuration done */
#define TFA9865_SYS_CTRL2		0x02
#define TFA9865_SYS_CTRL2_AUDFS		GENMASK(3, 0)	/* sample rate */
#define TFA9865_REVISIONNUMBER		0x03
#define TFA9865_REVISIONNUMBER_REV	GENMASK(7, 0)
#define TFA9865_REVISIONNUMBER_FAM	GENMASK(15, 8)
#define TFA9865_CLK_GATING_CTRL		0x04
#define TFA9865_CLK_GATING_CTRL_MANAOOSC BIT(6)	/* oscillator off in power down */
#define TFA9865_DEVICE_INFO		0x06
#define TFA9865_DEVICE_INFO_DEVREV	GENMASK(15, 8)
#define TFA9865_HIDE_UNHIDE_KEY		0x0f
#define TFA9865_STATUS_FLAGS2		0x12
#define TFA9865_STATUS_FLAGS2_MANSTATE	GENMASK(3, 0)	/* device manager state */
#define TFA9865_TDM_CFG0		0x20
#define TFA9865_TDM_CFG0_TDME		BIT(0)		/* enable TDM interface */
#define TFA9865_TDM_CFG0_TDMFSPOL	BIT(5)		/* frame sync polarity */
#define TFA9865_TDM_CFG0_TDMSLOTS	GENMASK(7, 6)	/* slots in frame */
#define TFA9865_TDM_CFG0_TDMSLLN	GENMASK(9, 8)	/* bits in slot */
#define TFA9865_TDM_CFG0_TDMSSIZE	GENMASK(11, 10)	/* sample size per slot */
#define TFA9865_TDM_CFG0_TDMNBCK	GENMASK(15, 12)	/* BCKs in frame */
#define TFA9865_TDM_CFG1		0x21
#define TFA9865_TDM_CFG1_TDMSPKS	8	/* slot for the amplifier input */
#define TFA9865_TDM_CFG1_TDMSPKS_MASK	GENMASK(11, 8)
#define TFA9865_TDM_GAIN		0x5f
#define TFA9865_TDM_GAIN_TDMSPKG	5	/* input attenuation */
#define TFA9865_TDM_GAIN_TDMSPKG_MAX	31
#define TFA9865_KEY1			0xa0
#define TFA9865_KEY2			0xa1
#define TFA9865_KEY1_SEED		0xfb

#define TFA9865_FAMILY			0x98
#define TFA9865_REVISION		0x66

#define TFA9865_MANSTATE_POWERDOWN	0
#define TFA9865_MANSTATE_WAIT_SRC	1

/* A register write of the vendor tuning container */
struct tfa9865_item {
	u8 reg;
	u16 mask;
	u16 val;
};

struct tfa9865_profile {
	const char *name;
	/* written when the profile is selected */
	struct tfa9865_item *enter;
	unsigned int num_enter;
	/* the "default" section, written when another profile is selected */
	struct tfa9865_item *leave;
	unsigned int num_leave;
	/* the profile runs the boost converter */
	bool boost;
	/* the profile keeps the amplifier powered down */
	bool standby;
};

struct tfa9865 {
	struct regmap *regmap;
	struct gpio_desc *reset_gpiod;
	/* Protects powered, unmuted, boost, standby and profile */
	struct mutex lock;
	bool powered;
	bool unmuted;
	/* TDM frame of 4 32-bit slots instead of the I2S slots set at reset */
	bool tdm;
	/* TDM slot of the amplifier input, -1 to keep the one programmed */
	int tdm_slot;

	/* Board settings and profiles of the vendor tuning container */
	struct tfa9865_item *dev_items;
	unsigned int num_dev_items;
	struct tfa9865_profile *profiles;
	const char **profile_names;
	unsigned int num_profiles;
	unsigned int profile;
	bool boost;
	bool boost_on;
	bool standby;
};

/*
 * The amplifier is enabled only while the output path is powered and the
 * stream is unmuted. Enabling it before the I2S clocks run makes it pop.
 */
static int tfa9865_update_ampe(struct tfa9865 *tfa9865)
{
	bool on = tfa9865->powered && tfa9865->unmuted && !tfa9865->standby;

	return regmap_update_bits(tfa9865->regmap, TFA9865_SYS_CTRL0,
				  BIT(TFA9865_SYS_CTRL0_AMPE),
				  on ? BIT(TFA9865_SYS_CTRL0_AMPE) : 0);
}

static int tfa9865_ampe_event(struct snd_soc_dapm_widget *w,
			      struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct tfa9865 *tfa9865 = snd_soc_component_get_drvdata(component);

	guard(mutex)(&tfa9865->lock);
	tfa9865->powered = SND_SOC_DAPM_EVENT_ON(event);

	return tfa9865_update_ampe(tfa9865);
}

/* The boost converter runs while the output is powered, if the profile wants it */
static int tfa9865_update_dca(struct tfa9865 *tfa9865)
{
	bool on = tfa9865->boost_on && tfa9865->boost && !tfa9865->standby;

	return regmap_update_bits(tfa9865->regmap, TFA9865_SYS_CTRL0,
				  BIT(TFA9865_SYS_CTRL0_DCA),
				  on ? BIT(TFA9865_SYS_CTRL0_DCA) : 0);
}

static int tfa9865_boost_event(struct snd_soc_dapm_widget *w,
			       struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct tfa9865 *tfa9865 = snd_soc_component_get_drvdata(component);

	guard(mutex)(&tfa9865->lock);
	tfa9865->boost_on = SND_SOC_DAPM_EVENT_ON(event);

	return tfa9865_update_dca(tfa9865);
}

static bool tfa9865_volatile_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case TFA9865_SYS_CTRL0 ... TFA9865_DEVICE_INFO:
	case 0x10 ... 0x15:	/* status and interrupt flags */
		return true;
	default:
		return false;
	}
}

static const struct regmap_config tfa9865_regmap = {
	.reg_bits = 8,
	.val_bits = 16,
	.max_register = 0xff,

	.volatile_reg = tfa9865_volatile_reg,
	.cache_type = REGCACHE_NONE,
};

static const char * const tdmspks_text[] = { "Left", "Right" };
static SOC_ENUM_SINGLE_DECL(tdmspks_enum, TFA9865_TDM_CFG1, TFA9865_TDM_CFG1_TDMSPKS,
			    tdmspks_text);
static const struct snd_kcontrol_new tdmspks_mux = SOC_DAPM_ENUM("Amp Input", tdmspks_enum);
static const struct snd_kcontrol_new amp_switch = SOC_DAPM_SINGLE_VIRT("Switch", 1);

static const struct snd_kcontrol_new tfa9865_controls[] = {
	/* The input attenuation has no documented scale, larger is quieter */
	SOC_SINGLE("Playback Volume", TFA9865_TDM_GAIN, TFA9865_TDM_GAIN_TDMSPKG,
		   TFA9865_TDM_GAIN_TDMSPKG_MAX, 1),
};

static const struct snd_soc_dapm_widget tfa9865_dapm_widgets[] = {
	SND_SOC_DAPM_OUTPUT("OUT"),
	SND_SOC_DAPM_SUPPLY("POWER", TFA9865_SYS_CTRL0, TFA9865_SYS_CTRL0_PWDN, 1, NULL, 0),
	SND_SOC_DAPM_SUPPLY("BOOST", SND_SOC_NOPM, 0, 0, tfa9865_boost_event,
			    SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD),
	SND_SOC_DAPM_OUT_DRV_E("AMPE", SND_SOC_NOPM, 0, 0, NULL, 0, tfa9865_ampe_event,
			       SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD),
	SND_SOC_DAPM_SWITCH("Amp", SND_SOC_NOPM, 0, 0, &amp_switch),

	SND_SOC_DAPM_MUX("Amp Input", SND_SOC_NOPM, 0, 0, &tdmspks_mux),
	SND_SOC_DAPM_AIF_IN("AIFINL", "HiFi Playback", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_IN("AIFINR", "HiFi Playback", 1, SND_SOC_NOPM, 0, 0),
};

static const struct snd_soc_dapm_route tfa9865_dapm_routes[] = {
	{"OUT", NULL, "AMPE"},
	{"AMPE", NULL, "POWER"},
	{"AMPE", NULL, "BOOST"},
	{"AMPE", NULL, "Amp"},
	{"Amp", "Switch", "Amp Input"},
	{"Amp Input", "Left", "AIFINL"},
	{"Amp Input", "Right", "AIFINR"},
};

/* Key 1 and key 2 give access to the protected registers */
static int tfa9865_unlock_keys(struct regmap *regmap)
{
	unsigned int seed;
	int ret;

	regmap_write(regmap, TFA9865_HIDE_UNHIDE_KEY, 0x5a6b);
	ret = regmap_read(regmap, TFA9865_KEY1_SEED, &seed);
	if (ret)
		return ret;
	regmap_write(regmap, TFA9865_KEY1, seed ^ 0x005a);

	return regmap_write(regmap, TFA9865_KEY2, 0x005a);
}

static void tfa9865_lock_keys(struct regmap *regmap)
{
	regmap_write(regmap, TFA9865_KEY2, 0);
	regmap_write(regmap, TFA9865_KEY1, 0);
	regmap_write(regmap, TFA9865_HIDE_UNHIDE_KEY, 0);
}

static int tfa9865_write_items(struct regmap *regmap, const struct tfa9865_item *items,
			       unsigned int num)
{
	unsigned int i;
	int ret;

	for (i = 0; i < num; i++) {
		ret = regmap_update_bits(regmap, items[i].reg, items[i].mask, items[i].val);
		if (ret)
			return ret;
	}

	return 0;
}

/* Leave the current profile (its default section) and enter a new one */
static int tfa9865_set_profile(struct tfa9865 *tfa9865, unsigned int profile, bool leave)
{
	const struct tfa9865_profile *old = &tfa9865->profiles[tfa9865->profile];
	const struct tfa9865_profile *new = &tfa9865->profiles[profile];
	struct regmap *regmap = tfa9865->regmap;
	int ret;

	ret = tfa9865_unlock_keys(regmap);
	if (ret)
		return ret;

	if (leave)
		ret = tfa9865_write_items(regmap, old->leave, old->num_leave);
	if (!ret)
		ret = tfa9865_write_items(regmap, new->enter, new->num_enter);

	tfa9865_lock_keys(regmap);
	if (ret)
		return ret;

	tfa9865->profile = profile;
	tfa9865->boost = new->boost;
	tfa9865->standby = new->standby;

	ret = tfa9865_update_ampe(tfa9865);
	if (ret)
		return ret;

	return tfa9865_update_dca(tfa9865);
}

static int tfa9865_profile_info(struct snd_kcontrol *kcontrol,
				struct snd_ctl_elem_info *uinfo)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct tfa9865 *tfa9865 = snd_soc_component_get_drvdata(component);

	return snd_ctl_enum_info(uinfo, 1, tfa9865->num_profiles, tfa9865->profile_names);
}

static int tfa9865_profile_get(struct snd_kcontrol *kcontrol,
			       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct tfa9865 *tfa9865 = snd_soc_component_get_drvdata(component);

	guard(mutex)(&tfa9865->lock);
	ucontrol->value.enumerated.item[0] = tfa9865->profile;

	return 0;
}

static int tfa9865_profile_put(struct snd_kcontrol *kcontrol,
			       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct tfa9865 *tfa9865 = snd_soc_component_get_drvdata(component);
	unsigned int profile = ucontrol->value.enumerated.item[0];
	int ret;

	if (profile >= tfa9865->num_profiles)
		return -EINVAL;

	guard(mutex)(&tfa9865->lock);
	if (profile == tfa9865->profile)
		return 0;

	ret = tfa9865_set_profile(tfa9865, profile, true);

	return ret ? ret : 1;
}

static const struct snd_kcontrol_new tfa9865_profile_control = {
	.iface	= SNDRV_CTL_ELEM_IFACE_MIXER,
	.name	= "Profile",
	.info	= tfa9865_profile_info,
	.get	= tfa9865_profile_get,
	.put	= tfa9865_profile_put,
};

static int tfa9865_component_probe(struct snd_soc_component *component)
{
	struct tfa9865 *tfa9865 = snd_soc_component_get_drvdata(component);

	if (!tfa9865->num_profiles)
		return 0;

	return snd_soc_add_component_controls(component, &tfa9865_profile_control, 1);
}

static const struct snd_soc_component_driver tfa9865_component = {
	.probe			= tfa9865_component_probe,
	.controls		= tfa9865_controls,
	.num_controls		= ARRAY_SIZE(tfa9865_controls),
	.dapm_widgets		= tfa9865_dapm_widgets,
	.num_dapm_widgets	= ARRAY_SIZE(tfa9865_dapm_widgets),
	.dapm_routes		= tfa9865_dapm_routes,
	.num_dapm_routes	= ARRAY_SIZE(tfa9865_dapm_routes),
	.use_pmdown_time	= 1,
	.endianness		= 1,
};

static const unsigned int tfa9865_rates[] = {
	8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000
};

static int tfa9865_find_sample_rate(unsigned int rate)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(tfa9865_rates); i++)
		if (tfa9865_rates[i] == rate)
			return i;

	return -EINVAL;
}

/*
 * TDM frame of 4 slots of 32 bits: the field values the vendor driver
 * programs for this frame on the Xiaomi POCO F8 Ultra (TDM_CFG0 0x4f41).
 * The encoding of other frames is not known.
 */
#define TFA9865_TDM_4X32_CFG0	(FIELD_PREP(TFA9865_TDM_CFG0_TDMSLOTS, 1) | \
				 FIELD_PREP(TFA9865_TDM_CFG0_TDMSLLN, 3) | \
				 FIELD_PREP(TFA9865_TDM_CFG0_TDMSSIZE, 3) | \
				 FIELD_PREP(TFA9865_TDM_CFG0_TDMNBCK, 4))
#define TFA9865_TDM_CFG0_FRAME	(TFA9865_TDM_CFG0_TDMFSPOL | TFA9865_TDM_CFG0_TDMSLOTS | \
				 TFA9865_TDM_CFG0_TDMSLLN | TFA9865_TDM_CFG0_TDMSSIZE | \
				 TFA9865_TDM_CFG0_TDMNBCK)
/* The I2S frame set at reset: 2 slots of 32 bits (TDM_CFG0 0x2f21) */
#define TFA9865_I2S_2X32_CFG0	(TFA9865_TDM_CFG0_TDMFSPOL | \
				 FIELD_PREP(TFA9865_TDM_CFG0_TDMSLOTS, 0) | \
				 FIELD_PREP(TFA9865_TDM_CFG0_TDMSLLN, 3) | \
				 FIELD_PREP(TFA9865_TDM_CFG0_TDMSSIZE, 3) | \
				 FIELD_PREP(TFA9865_TDM_CFG0_TDMNBCK, 2))

static int tfa9865_set_tdm_slot(struct snd_soc_dai *dai, unsigned int tx_mask,
				unsigned int rx_mask, int slots, int slot_width)
{
	struct tfa9865 *tfa9865 = snd_soc_component_get_drvdata(dai->component);

	if (!slots) {
		tfa9865->tdm = false;
		tfa9865->tdm_slot = -1;
		return 0;
	}

	if (slots != 4 || slot_width != 32) {
		dev_err(dai->dev, "unsupported TDM frame: %d slots of %d bits\n",
			slots, slot_width);
		return -EINVAL;
	}

	/*
	 * The amplifier plays one slot. Without an RX mask it keeps the slot
	 * programmed, e.g. by the vendor tuning container: several amplifiers
	 * of one link then play their own slot.
	 */
	if (rx_mask && (hweight32(rx_mask) != 1 || __ffs(rx_mask) >= slots)) {
		dev_err(dai->dev, "unsupported TDM rx mask: %#x\n", rx_mask);
		return -EINVAL;
	}

	tfa9865->tdm = true;
	tfa9865->tdm_slot = rx_mask ? __ffs(rx_mask) : -1;

	return 0;
}

/*
 * No default masks: without an RX mask the amplifier keeps its programmed
 * slot (see tfa9865_set_tdm_slot), the generic translation would make it
 * the first slots of the frame.
 */
static int tfa9865_xlate_tdm_slot_mask(unsigned int slots, unsigned int *tx_mask,
				       unsigned int *rx_mask)
{
	return 0;
}

static int tfa9865_set_tdm(struct tfa9865 *tfa9865)
{
	struct regmap *regmap = tfa9865->regmap;
	unsigned int frame = tfa9865->tdm ? TFA9865_TDM_4X32_CFG0 : TFA9865_I2S_2X32_CFG0;
	int ret;

	/* Stop the TDM interface while its frame changes */
	ret = regmap_clear_bits(regmap, TFA9865_TDM_CFG0, TFA9865_TDM_CFG0_TDME);
	if (ret)
		return ret;

	ret = regmap_update_bits(regmap, TFA9865_TDM_CFG0, TFA9865_TDM_CFG0_FRAME, frame);
	if (ret)
		return ret;

	if (tfa9865->tdm && tfa9865->tdm_slot >= 0) {
		ret = regmap_update_bits(regmap, TFA9865_TDM_CFG1, TFA9865_TDM_CFG1_TDMSPKS_MASK,
					 FIELD_PREP(TFA9865_TDM_CFG1_TDMSPKS_MASK,
						    tfa9865->tdm_slot));
		if (ret)
			return ret;
	}

	return regmap_set_bits(regmap, TFA9865_TDM_CFG0, TFA9865_TDM_CFG0_TDME);
}

static int tfa9865_hw_params(struct snd_pcm_substream *substream,
			     struct snd_pcm_hw_params *params,
			     struct snd_soc_dai *dai)
{
	struct snd_soc_component *component = dai->component;
	struct tfa9865 *tfa9865 = snd_soc_component_get_drvdata(component);
	int sr, ret;

	/* Only 32-bit slots are supported: the I2S slots set at reset, or TDM */
	if (params_physical_width(params) != 32) {
		dev_err(component->dev, "unsupported slot width: %d\n",
			params_physical_width(params));
		return -EINVAL;
	}

	sr = tfa9865_find_sample_rate(params_rate(params));
	if (sr < 0) {
		dev_err(component->dev, "unsupported sample rate: %d\n",
			params_rate(params));
		return sr;
	}

	/*
	 * Program the frame of the link: the vendor container may have set a
	 * TDM frame, which an I2S link has to undo.
	 */
	ret = tfa9865_set_tdm(tfa9865);
	if (ret)
		return ret;

	return snd_soc_component_update_bits(component, TFA9865_SYS_CTRL2,
					     TFA9865_SYS_CTRL2_AUDFS,
					     FIELD_PREP(TFA9865_SYS_CTRL2_AUDFS, sr));
}

static int tfa9865_mute_stream(struct snd_soc_dai *dai, int mute, int stream)
{
	struct tfa9865 *tfa9865 = snd_soc_component_get_drvdata(dai->component);

	guard(mutex)(&tfa9865->lock);
	tfa9865->unmuted = !mute;

	return tfa9865_update_ampe(tfa9865);
}

static const struct snd_soc_dai_ops tfa9865_dai_ops = {
	.hw_params = tfa9865_hw_params,
	.set_tdm_slot = tfa9865_set_tdm_slot,
	.xlate_tdm_slot_mask = tfa9865_xlate_tdm_slot_mask,
	.mute_stream = tfa9865_mute_stream,
	.no_capture_mute = 1,
};

static struct snd_soc_dai_driver tfa9865_dai = {
	.name = "tfa9865-hifi",
	.playback = {
		.stream_name	= "HiFi Playback",
		.formats	= SNDRV_PCM_FMTBIT_S32_LE,
		.rates		= SNDRV_PCM_RATE_8000_48000,
		.rate_min	= 8000,
		.rate_max	= 48000,
		.channels_min	= 1,
		/* 2 I2S slots, or a TDM frame of up to 4 slots shared by several amplifiers */
		.channels_max	= 4,
	},
	.ops = &tfa9865_dai_ops,
};

static int tfa9865_wait_manstate(struct tfa9865 *tfa9865, unsigned int state)
{
	unsigned int val;

	return regmap_read_poll_timeout(tfa9865->regmap, TFA9865_STATUS_FLAGS2, val,
					FIELD_GET(TFA9865_STATUS_FLAGS2_MANSTATE, val) == state,
					1000, 50000);
}

static const struct reg_sequence tfa9865_b0_init[] = {
	/* "generated code" version 2 for TFA9865 B0 from the NXP driver */
	{ 0x00, 0xf241 },
	{ 0x02, 0x0c28 },
	{ 0x08, 0x009a },
	{ 0x50, 0xc000 },
	{ 0x54, 0x10e0 },
	{ 0x5a, 0x5f5e },
	{ 0x5b, 0x74e2 },
	{ 0x5c, 0xb02b },
	{ 0x5f, 0x00a0 },
	{ 0x62, 0x06c4 },
	{ 0x63, 0x80d4 },
	{ 0x65, 0x0c58 },
	{ 0x67, 0x006e },
	{ 0x68, 0x0820 },
	{ 0x69, 0x0119 },
	{ 0x74, 0x6028 },
	{ 0x75, 0x1daa },
	{ 0x78, 0x0001 },
	{ 0x7c, 0x10f2 },
	{ 0xdd, 0x01b6 },
};

static int tfa9865_init(struct tfa9865 *tfa9865)
{
	struct regmap *regmap = tfa9865->regmap;
	int ret;

	/*
	 * Start from the register defaults, also when the device stayed
	 * powered (no reset GPIO, driver rebind). This clears MANSCONF, so
	 * the device manager waits in WAIT_SRC below.
	 */
	ret = regmap_write(regmap, TFA9865_SYS_CTRL0, TFA9865_SYS_CTRL0_I2CR);
	if (ret)
		return ret;
	usleep_range(1000, 2000);

	/* Leave power down to make the protected registers accessible */
	regmap_clear_bits(regmap, TFA9865_SYS_CTRL0, BIT(TFA9865_SYS_CTRL0_PWDN));
	regmap_clear_bits(regmap, TFA9865_CLK_GATING_CTRL, TFA9865_CLK_GATING_CTRL_MANAOOSC);
	ret = tfa9865_wait_manstate(tfa9865, TFA9865_MANSTATE_WAIT_SRC);
	if (ret)
		return ret;

	ret = tfa9865_unlock_keys(regmap);
	if (ret)
		return ret;

	ret = regmap_multi_reg_write(regmap, tfa9865_b0_init, ARRAY_SIZE(tfa9865_b0_init));

	/* The board settings of the vendor container go on top */
	if (!ret)
		ret = tfa9865_write_items(regmap, tfa9865->dev_items, tfa9865->num_dev_items);

	tfa9865_lock_keys(regmap);
	if (ret)
		return ret;

	/* Go back to power down with the oscillator off */
	regmap_set_bits(regmap, TFA9865_SYS_CTRL0, BIT(TFA9865_SYS_CTRL0_PWDN));
	ret = tfa9865_wait_manstate(tfa9865, TFA9865_MANSTATE_POWERDOWN);
	if (ret)
		return ret;
	regmap_set_bits(regmap, TFA9865_CLK_GATING_CTRL, TFA9865_CLK_GATING_CTRL_MANAOOSC);

	/* Input attenuation used by the vendor configuration */
	regmap_update_bits(regmap, TFA9865_TDM_GAIN,
			   TFA9865_TDM_GAIN_TDMSPKG_MAX << TFA9865_TDM_GAIN_TDMSPKG,
			   5 << TFA9865_TDM_GAIN_TDMSPKG);

	/* Start in the first profile of the container, as the vendor driver */
	if (tfa9865->num_profiles) {
		ret = tfa9865_set_profile(tfa9865, 0, false);
		if (ret)
			return ret;
	}

	/* Configuration done, let the device manager start on power up */
	return regmap_set_bits(regmap, TFA9865_SYS_CTRL1, TFA9865_SYS_CTRL1_MANSCONF);
}

/*
 * The vendor tuning container (tfa98xx.cnt), little endian and packed, as
 * in the NXP tfa98xx driver: a header with an index of device lists, each
 * of them a list of descriptors (board settings, then the profiles).
 */
#define TFA_CNT_HDR_NDEV	40
#define TFA_CNT_HDR_INDEX	46
#define TFA_DSC_OFFSET(d)	((d) & 0xffffff)
#define TFA_DSC_TYPE(d)		((d) >> 24)

enum {
	TFA_DSC_PROFILE = 1,
	TFA_DSC_REGISTER = 2,
	TFA_DSC_STRING = 3,
	TFA_DSC_FILE = 4,
	TFA_DSC_PATCH = 5,
	TFA_DSC_BITFIELD = 16,
	TFA_DSC_DEFAULT = 17,
};

/* Fields the driver controls itself: power down, amplifier, boost, sample rate */
#define TFA9865_OWN_CTRL0	(BIT(TFA9865_SYS_CTRL0_PWDN) | TFA9865_SYS_CTRL0_I2CR | \
				 BIT(TFA9865_SYS_CTRL0_AMPE) | BIT(TFA9865_SYS_CTRL0_DCA))
#define TFA9865_OWN_CTRL1	TFA9865_SYS_CTRL1_MANSCONF
#define TFA9865_OWN_CTRL2	TFA9865_SYS_CTRL2_AUDFS

static bool tfa_cnt_has(const struct firmware *fw, u32 off, size_t len)
{
	return off <= fw->size && len <= fw->size - off;
}

static int tfa_cnt_desc(const struct firmware *fw, u32 off, u32 *desc)
{
	if (!tfa_cnt_has(fw, off, 4))
		return -EINVAL;
	*desc = get_unaligned_le32(fw->data + off);

	return 0;
}

static const char *tfa_cnt_string(const struct firmware *fw, u32 desc)
{
	u32 off = TFA_DSC_OFFSET(desc);

	if (TFA_DSC_TYPE(desc) != TFA_DSC_STRING || off >= fw->size ||
	    !memchr(fw->data + off, 0, fw->size - off))
		return NULL;

	return (const char *)fw->data + off;
}

/*
 * Turn a bitfield or register descriptor into a register write. Fields the
 * driver controls are left out; in a profile, the boost and power down bits
 * set what the profile wants of them.
 */
static int tfa_cnt_item(const struct firmware *fw, u32 desc, struct tfa9865_item *item,
			struct tfa9865_profile *prof)
{
	u32 off = TFA_DSC_OFFSET(desc);
	unsigned int pos, len;
	u16 field, value;

	switch (TFA_DSC_TYPE(desc)) {
	case TFA_DSC_BITFIELD:
		if (!tfa_cnt_has(fw, off, 4))
			return -EINVAL;
		value = get_unaligned_le16(fw->data + off);
		field = get_unaligned_le16(fw->data + off + 2);
		pos = (field >> 4) & 0xf;
		len = (field & 0xf) + 1;
		if (pos + len > 16)
			return -EINVAL;
		item->reg = field >> 8;
		item->mask = GENMASK(pos + len - 1, pos);
		item->val = (value << pos) & item->mask;
		break;
	case TFA_DSC_REGISTER:
		if (!tfa_cnt_has(fw, off, 5))
			return -EINVAL;
		item->reg = fw->data[off];
		item->val = get_unaligned_le16(fw->data + off + 1);
		item->mask = get_unaligned_le16(fw->data + off + 3);
		item->val &= item->mask;
		break;
	default:
		return 0;	/* not a register write */
	}

	switch (item->reg) {
	case TFA9865_SYS_CTRL0:
		if (prof && (item->mask & BIT(TFA9865_SYS_CTRL0_DCA)))
			prof->boost = item->val & BIT(TFA9865_SYS_CTRL0_DCA);
		if (prof && (item->mask & BIT(TFA9865_SYS_CTRL0_PWDN)))
			prof->standby = item->val & BIT(TFA9865_SYS_CTRL0_PWDN);
		item->mask &= ~TFA9865_OWN_CTRL0;
		break;
	case TFA9865_SYS_CTRL1:
		item->mask &= ~TFA9865_OWN_CTRL1;
		break;
	case TFA9865_SYS_CTRL2:
		item->mask &= ~TFA9865_OWN_CTRL2;
		break;
	}
	item->val &= item->mask;

	return item->mask ? 1 : 0;
}

/* Collect the register writes of a descriptor list, up to a stop type */
static int tfa_cnt_items(struct device *dev, const struct firmware *fw, u32 list,
			 unsigned int num, struct tfa9865_item **items,
			 unsigned int *num_items, struct tfa9865_profile *prof,
			 unsigned int *next)
{
	struct tfa9865_item item;
	unsigned int i;
	u32 desc;
	int ret;

	*items = devm_kcalloc(dev, num, sizeof(**items), GFP_KERNEL);
	if (!*items)
		return -ENOMEM;
	*num_items = 0;

	for (i = 0; i < num; i++) {
		ret = tfa_cnt_desc(fw, list + 4 * i, &desc);
		if (ret)
			return ret;

		switch (TFA_DSC_TYPE(desc)) {
		case TFA_DSC_PROFILE:
		case TFA_DSC_FILE:
		case TFA_DSC_PATCH:
		case TFA_DSC_DEFAULT:
			goto out;
		}

		ret = tfa_cnt_item(fw, desc, &item, prof);
		if (ret < 0)
			return ret;
		if (ret)
			(*items)[(*num_items)++] = item;
	}
out:
	if (next)
		*next = i;

	return 0;
}

static int tfa9865_parse_profile(struct device *dev, const struct firmware *fw, u32 off,
				 struct tfa9865_profile *prof)
{
	unsigned int num, skip;
	u32 desc;
	int ret;

	if (!tfa_cnt_has(fw, off, 8) || !fw->data[off])
		return -EINVAL;
	num = fw->data[off] - 1;	/* items, without the name */
	ret = tfa_cnt_desc(fw, off + 4, &desc);
	if (ret)
		return ret;
	prof->name = tfa_cnt_string(fw, desc);
	if (!prof->name || !tfa_cnt_has(fw, off + 8, 4 * num))
		return -EINVAL;

	ret = tfa_cnt_items(dev, fw, off + 8, num, &prof->enter, &prof->num_enter,
			    prof, &skip);
	if (ret)
		return ret;

	/* What follows the default marker restores the settings on leaving */
	if (skip < num) {
		ret = tfa_cnt_items(dev, fw, off + 8 + 4 * (skip + 1), num - skip - 1,
				    &prof->leave, &prof->num_leave, NULL, NULL);
		if (ret)
			return ret;
	}

	return 0;
}

static int tfa9865_parse_cnt(struct tfa9865 *tfa9865, struct device *dev,
			     const struct firmware *fw, unsigned int addr)
{
	unsigned int ndev, d, i, num, nprof = 0;
	u32 desc, off = 0;
	int ret;

	if (!tfa_cnt_has(fw, 0, TFA_CNT_HDR_INDEX) || memcmp(fw->data, "PM", 2))
		return -EINVAL;

	/* Find the device list of this amplifier by its I2C address */
	ndev = get_unaligned_le16(fw->data + TFA_CNT_HDR_NDEV);
	for (d = 0; d < ndev; d++) {
		ret = tfa_cnt_desc(fw, TFA_CNT_HDR_INDEX + 4 * d, &desc);
		if (ret)
			return ret;
		off = TFA_DSC_OFFSET(desc);
		if (!tfa_cnt_has(fw, off, 12))
			return -EINVAL;
		if (fw->data[off + 2] == addr)
			break;
	}
	if (d == ndev)
		return -ENOENT;

	num = fw->data[off];
	if (!tfa_cnt_has(fw, off + 12, 4 * num))
		return -EINVAL;

	/* The board settings come first */
	ret = tfa_cnt_items(dev, fw, off + 12, num, &tfa9865->dev_items,
			    &tfa9865->num_dev_items, NULL, NULL);
	if (ret)
		return ret;

	for (i = 0; i < num; i++)
		if (TFA_DSC_TYPE(get_unaligned_le32(fw->data + off + 12 + 4 * i)) ==
		    TFA_DSC_PROFILE)
			nprof++;
	if (!nprof)
		return 0;

	tfa9865->profiles = devm_kcalloc(dev, nprof, sizeof(*tfa9865->profiles), GFP_KERNEL);
	tfa9865->profile_names = devm_kcalloc(dev, nprof, sizeof(char *), GFP_KERNEL);
	if (!tfa9865->profiles || !tfa9865->profile_names)
		return -ENOMEM;

	for (i = 0; i < num; i++) {
		struct tfa9865_profile *prof = &tfa9865->profiles[tfa9865->num_profiles];

		desc = get_unaligned_le32(fw->data + off + 12 + 4 * i);
		if (TFA_DSC_TYPE(desc) != TFA_DSC_PROFILE)
			continue;

		ret = tfa9865_parse_profile(dev, fw, TFA_DSC_OFFSET(desc), prof);
		if (ret)
			return ret;

		/* The firmware is released after probe */
		prof->name = devm_kstrdup(dev, prof->name, GFP_KERNEL);
		if (!prof->name)
			return -ENOMEM;
		tfa9865->profile_names[tfa9865->num_profiles++] = prof->name;
	}

	return 0;
}

static int tfa9865_load_cnt(struct tfa9865 *tfa9865, struct i2c_client *i2c)
{
	struct device *dev = &i2c->dev;
	const struct firmware *fw;
	const char *name;
	int ret;

	if (device_property_read_string(dev, "firmware-name", &name))
		return 0;

	ret = request_firmware(&fw, name, dev);
	if (ret)
		return dev_err_probe(dev, ret, "failed to load %s\n", name);

	ret = tfa9865_parse_cnt(tfa9865, dev, fw, i2c->addr);
	release_firmware(fw);
	if (ret)
		return dev_err_probe(dev, ret, "no valid entry for 0x%02x in %s\n",
				     i2c->addr, name);

	dev_dbg(dev, "%s: %u board settings, %u profiles\n", name,
		tfa9865->num_dev_items, tfa9865->num_profiles);

	return 0;
}

static int tfa9865_i2c_probe(struct i2c_client *i2c)
{
	struct device *dev = &i2c->dev;
	struct tfa9865 *tfa9865;
	unsigned int val, devrev;
	int ret;

	tfa9865 = devm_kzalloc(dev, sizeof(*tfa9865), GFP_KERNEL);
	if (!tfa9865)
		return -ENOMEM;

	i2c_set_clientdata(i2c, tfa9865);
	tfa9865->tdm_slot = -1;
	/* Without a tuning container the boost converter runs with the output */
	tfa9865->boost = true;

	ret = devm_mutex_init(dev, &tfa9865->lock);
	if (ret)
		return ret;

	ret = devm_regulator_get_enable_optional(dev, "vddd");
	if (ret && ret != -ENODEV)
		return dev_err_probe(dev, ret, "failed to enable vddd supply\n");

	tfa9865->reset_gpiod = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(tfa9865->reset_gpiod))
		return dev_err_probe(dev, PTR_ERR(tfa9865->reset_gpiod),
				     "failed to get reset gpio\n");
	if (tfa9865->reset_gpiod) {
		usleep_range(1000, 2000);
		gpiod_set_value_cansleep(tfa9865->reset_gpiod, 0);
		usleep_range(1000, 2000);
	}

	tfa9865->regmap = devm_regmap_init_i2c(i2c, &tfa9865_regmap);
	if (IS_ERR(tfa9865->regmap))
		return PTR_ERR(tfa9865->regmap);

	ret = regmap_read(tfa9865->regmap, TFA9865_REVISIONNUMBER, &val);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read revision number\n");

	if (FIELD_GET(TFA9865_REVISIONNUMBER_FAM, val) != TFA9865_FAMILY ||
	    FIELD_GET(TFA9865_REVISIONNUMBER_REV, val) != TFA9865_REVISION)
		return dev_err_probe(dev, -ENODEV, "unknown revision number %#x\n", val);

	ret = regmap_read(tfa9865->regmap, TFA9865_DEVICE_INFO, &val);
	if (ret)
		return ret;

	/* Only the B0 init sequence is known */
	devrev = FIELD_GET(TFA9865_DEVICE_INFO_DEVREV, val);
	if (((devrev >> 2) & 0x3) != 1 || (devrev & 0xf0))
		return dev_err_probe(dev, -ENODEV, "unsupported device revision %#x\n", devrev);

	ret = tfa9865_load_cnt(tfa9865, i2c);
	if (ret)
		return ret;

	ret = tfa9865_init(tfa9865);
	if (ret)
		return dev_err_probe(dev, ret, "failed to initialize\n");

	return devm_snd_soc_register_component(dev, &tfa9865_component, &tfa9865_dai, 1);
}

static const struct of_device_id tfa9865_of_match[] = {
	{ .compatible = "nxp,tfa9865" },
	{ }
};
MODULE_DEVICE_TABLE(of, tfa9865_of_match);

static struct i2c_driver tfa9865_i2c_driver = {
	.driver = {
		.name = "tfa9865",
		.of_match_table = tfa9865_of_match,
	},
	.probe = tfa9865_i2c_probe,
};
module_i2c_driver(tfa9865_i2c_driver);

MODULE_DESCRIPTION("ASoC NXP TFA9865 speaker amplifier driver");
MODULE_LICENSE("GPL");
