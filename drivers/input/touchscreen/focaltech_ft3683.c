// SPDX-License-Identifier: GPL-2.0-only
/*
 * FocalTech FT3683 SPI touchscreen driver
 *
 * The controller runs its firmware from internal flash. The host powers it
 * up, releases reset, switches it from raw frame streaming to on-chip touch
 * point reporting and then reads the touch report over SPI every time the
 * interrupt line is asserted.
 *
 * SPI framing, all transfers full duplex with CS held for the whole frame:
 *
 *   write: reg, 0x00, len[15:8], len[7:0], 3 dummy bytes, len data bytes
 *   read:  reg, 0xa0, len[15:8], len[7:0], 3 dummy bytes, then the device
 *          shifts out len data bytes followed by a little endian
 *          CRC-16/CCITT (poly 0x8408, init 0xffff) of the data
 *
 * Byte 3 of the received frame carries the device status: bits 7 and 5
 * flag a failed transfer.
 */

#include <linux/crc-ccitt.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/interrupt.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/pinctrl/consumer.h>
#include <linux/regulator/consumer.h>
#include <linux/spi/spi.h>
#include <linux/unaligned.h>

#define FT3683_CMD_WRITE		0x00
#define FT3683_CMD_READ			0xa0	/* read, data CRC enabled */
#define FT3683_HDR_LEN			7	/* reg, cmd, len (2), 3 dummy */
#define FT3683_CRC_LEN			2
#define FT3683_STATUS_ERR		0xa0
#define FT3683_XFER_RETRIES		3
#define FT3683_XFER_RETRY_US		150

#define FT3683_REG_TOUCH		0x01
#define FT3683_REG_REPORT_MODE		0x9e
#define FT3683_REPORT_MODE_TIC		0x00	/* touch points */
#define FT3683_REPORT_MODE_THP		0x41	/* raw AFE frames */
#define FT3683_REG_CHIP_ID2		0x9f
#define FT3683_REG_CHIP_ID		0xa3
#define FT3683_REG_FW_VER		0xa6
#define FT3683_REG_HOST_RST_FLAG	0xb6

#define FT3683_CHIP_ID			0x36
#define FT3683_CHIP_ID2			0x83

#define FT3683_MAX_TOUCHES		10

/*
 * Touch report, starting at register 0x01:
 *
 *   [1]  event type in bits 7:4, number of points in bits 3:0
 *
 * Event type 0: points of 6 bytes from offset 2, whole-pixel coordinates.
 * Event type 2: points of 8 bytes from offset 4, 1/16 pixel coordinates.
 * Event type 8: points of 6 bytes from offset 4, whole-pixel coordinates.
 *
 * All point formats start with:
 *   [0]  event in bits 7:6, X high nibble in bits 3:0
 *   [1]  X
 *   [2]  slot id in bits 7:4, Y high nibble in bits 3:0
 *   [3]  Y
 * Type 0/8 continue with [4] pressure, [5] area. Type 2 continues with
 * [4] X fraction in bits 7:4, Y fraction in bits 3:0, [5] major, [6] minor.
 *
 * Coordinates are always reported to userspace in 1/16 pixel units.
 */
#define FT3683_TOUCH_TYPE		1
#define FT3683_TYPE_DEFAULT		0x0
#define FT3683_TYPE_HIRES		0x2
#define FT3683_TYPE_EXTRA		0x8
#define FT3683_POINT_LEN		6
#define FT3683_POINT_LEN_HIRES		8
#define FT3683_TOUCH_LEN		(4 + FT3683_MAX_TOUCHES * FT3683_POINT_LEN_HIRES)
#define FT3683_SUBPIXEL_SHIFT		4

#define FT3683_EVENT_DOWN		0
#define FT3683_EVENT_UP			1
#define FT3683_EVENT_CONTACT		2

#define FT3683_MAX_DATA_LEN		FT3683_TOUCH_LEN
#define FT3683_BUF_LEN			(FT3683_HDR_LEN + FT3683_MAX_DATA_LEN + FT3683_CRC_LEN)

#define FT3683_RESET_DELAY_MS		100
#define FT3683_ID_POLL_MS		200
#define FT3683_ID_TIMEOUT_MS		1000

struct ft3683_ts {
	struct spi_device *spi;
	struct input_dev *input;
	struct touchscreen_properties prop;
	struct gpio_desc *reset_gpio;
	struct regulator *avdd;
	struct regulator *iovdd;
	bool powered;

	/*
	 * Bus buffers. The interrupt is disabled whenever the bus is used
	 * outside of the interrupt thread, so they need no locking.
	 */
	u8 tx[FT3683_BUF_LEN] ____cacheline_aligned;
	u8 rx[FT3683_BUF_LEN] ____cacheline_aligned;
};

static int ft3683_spi_sync(struct ft3683_ts *ts, size_t len)
{
	struct spi_transfer xfer = {
		.tx_buf = ts->tx,
		.rx_buf = ts->rx,
		.len = len,
	};
	int error;

	error = spi_sync_transfer(ts->spi, &xfer, 1);
	if (error)
		return error;

	if (ts->rx[3] & FT3683_STATUS_ERR)
		return -EIO;

	return 0;
}

static void ft3683_fill_header(struct ft3683_ts *ts, u8 reg, u8 cmd,
			       size_t len)
{
	memset(ts->tx, 0, FT3683_HDR_LEN);
	ts->tx[0] = reg;
	ts->tx[1] = cmd;
	put_unaligned_be16(len, &ts->tx[2]);
}

static int ft3683_read(struct ft3683_ts *ts, u8 reg, void *val, size_t len)
{
	const u8 *data = &ts->rx[FT3683_HDR_LEN];
	int retry;
	int error;

	if (WARN_ON(!len || len > FT3683_MAX_DATA_LEN))
		return -EINVAL;

	ft3683_fill_header(ts, reg, FT3683_CMD_READ, len);
	memset(&ts->tx[FT3683_HDR_LEN], 0, len + FT3683_CRC_LEN);

	for (retry = 0; retry < FT3683_XFER_RETRIES; retry++) {
		if (retry)
			usleep_range(FT3683_XFER_RETRY_US,
				     FT3683_XFER_RETRY_US + 50);

		error = ft3683_spi_sync(ts, FT3683_HDR_LEN + len +
					    FT3683_CRC_LEN);
		if (error)
			continue;

		if (crc_ccitt(0xffff, data, len) !=
		    get_unaligned_le16(&data[len])) {
			error = -EBADMSG;
			continue;
		}

		memcpy(val, data, len);
		return 0;
	}

	return error;
}

static int ft3683_write(struct ft3683_ts *ts, u8 reg, const void *val,
			size_t len)
{
	size_t xfer_len = len ? FT3683_HDR_LEN + len : 4;
	int retry;
	int error;

	if (WARN_ON(len > FT3683_MAX_DATA_LEN))
		return -EINVAL;

	ft3683_fill_header(ts, reg, FT3683_CMD_WRITE, len);
	if (len)
		memcpy(&ts->tx[FT3683_HDR_LEN], val, len);

	for (retry = 0; retry < FT3683_XFER_RETRIES; retry++) {
		if (retry)
			usleep_range(FT3683_XFER_RETRY_US,
				     FT3683_XFER_RETRY_US + 50);

		error = ft3683_spi_sync(ts, xfer_len);
		if (!error)
			return 0;
	}

	return error;
}

static int ft3683_read_reg(struct ft3683_ts *ts, u8 reg, u8 *val)
{
	return ft3683_read(ts, reg, val, 1);
}

static int ft3683_write_reg(struct ft3683_ts *ts, u8 reg, u8 val)
{
	return ft3683_write(ts, reg, &val, 1);
}

static void ft3683_report_point(struct ft3683_ts *ts, const u8 *p, bool hires)
{
	unsigned int slot = p[2] >> 4;
	unsigned int event = p[0] >> 6;
	unsigned int x, y;
	bool down;

	if (slot >= FT3683_MAX_TOUCHES)
		return;

	x = ((p[0] & 0x0f) << 8) | p[1];
	y = ((p[2] & 0x0f) << 8) | p[3];
	x <<= FT3683_SUBPIXEL_SHIFT;
	y <<= FT3683_SUBPIXEL_SHIFT;
	if (hires) {
		x |= p[4] >> 4;
		y |= p[4] & 0x0f;
	}

	down = event == FT3683_EVENT_DOWN || event == FT3683_EVENT_CONTACT;

	input_mt_slot(ts->input, slot);
	if (!input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, down))
		return;

	touchscreen_report_pos(ts->input, &ts->prop, x, y, true);
	/* area for 6 byte points, major axis for 8 byte points */
	input_report_abs(ts->input, ABS_MT_TOUCH_MAJOR, p[5]);
}

/* An empty frame releases every active slot (INPUT_MT_DROP_UNUSED). */
static void ft3683_release_contacts(struct ft3683_ts *ts)
{
	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
}

static int ft3683_wait_ready(struct ft3683_ts *ts)
{
	unsigned int elapsed = 0;
	u8 id = 0;
	int error;

	for (;;) {
		error = ft3683_read_reg(ts, FT3683_REG_CHIP_ID, &id);
		if (!error && id == FT3683_CHIP_ID)
			return 0;

		if (elapsed >= FT3683_ID_TIMEOUT_MS)
			break;

		msleep(FT3683_ID_POLL_MS);
		elapsed += FT3683_ID_POLL_MS;
	}

	dev_err(&ts->spi->dev, "controller not ready (id %#04x, error %d)\n",
		id, error);
	return error ?: -ENODEV;
}

/*
 * The firmware comes out of reset streaming raw AFE frames for touch host
 * processing ("a5 5f" frames, ~140 Hz, with or without a finger). Switch it
 * to report touch points computed on the controller.
 */
static int ft3683_set_report_mode(struct ft3683_ts *ts)
{
	int retry;
	int error;
	u8 val = 0;

	for (retry = 0; retry < FT3683_XFER_RETRIES; retry++) {
		error = ft3683_write_reg(ts, FT3683_REG_REPORT_MODE,
					 FT3683_REPORT_MODE_TIC);
		if (!error)
			error = ft3683_read_reg(ts, FT3683_REG_REPORT_MODE, &val);
		if (!error && val == FT3683_REPORT_MODE_TIC)
			return 0;

		usleep_range(1000, 2000);
	}

	dev_err(&ts->spi->dev, "failed to select point reporting (%d, %#04x)\n",
		error, val);
	return error ?: -EIO;
}

/*
 * The firmware restarted on its own (watchdog, ESD, panel power cycle) and
 * came back streaming raw frames: release every contact and select point
 * reporting again.
 */
static void ft3683_recover(struct ft3683_ts *ts)
{
	struct device *dev = &ts->spi->dev;
	int error;

	ft3683_release_contacts(ts);

	error = ft3683_wait_ready(ts);
	if (!error)
		error = ft3683_set_report_mode(ts);
	if (error)
		dev_err_ratelimited(dev, "failed to recover after firmware restart: %d\n",
				    error);
	else
		dev_info_ratelimited(dev, "firmware restarted, point reporting restored\n");
}

static irqreturn_t ft3683_irq(int irq, void *dev_id)
{
	struct ft3683_ts *ts = dev_id;
	struct device *dev = &ts->spi->dev;
	u8 buf[FT3683_TOUCH_LEN];
	unsigned int type, num, i;
	size_t offset, stride;
	bool hires = false;
	u8 mode;
	int error;

	error = ft3683_read(ts, FT3683_REG_TOUCH, buf, sizeof(buf));
	if (error) {
		dev_err_ratelimited(dev, "failed to read touch data: %d\n",
				    error);
		return IRQ_HANDLED;
	}

	/* Firmware (re)started: drop every contact and set it up again. */
	if (get_unaligned_be32(&buf[1]) == 0xffffffff) {
		ft3683_recover(ts);
		return IRQ_HANDLED;
	}

	type = buf[FT3683_TOUCH_TYPE] >> 4;
	num = buf[FT3683_TOUCH_TYPE] & 0x0f;

	switch (type) {
	case FT3683_TYPE_DEFAULT:
		/* Every slot is sent, terminated by an invalid id. */
		offset = 2;
		stride = FT3683_POINT_LEN;
		num = FT3683_MAX_TOUCHES;
		break;
	case FT3683_TYPE_HIRES:
		offset = 4;
		stride = FT3683_POINT_LEN_HIRES;
		hires = true;
		break;
	case FT3683_TYPE_EXTRA:
		offset = 4;
		stride = FT3683_POINT_LEN;
		break;
	default:
		/*
		 * Raw frame streaming also ends up here: check that point
		 * reporting is still selected.
		 */
		dev_dbg(dev, "ignoring event type %#x\n", type);
		if (!ft3683_read_reg(ts, FT3683_REG_REPORT_MODE, &mode) &&
		    mode != FT3683_REPORT_MODE_TIC)
			ft3683_recover(ts);
		return IRQ_HANDLED;
	}

	num = min(num, FT3683_MAX_TOUCHES);
	for (i = 0; i < num; i++) {
		const u8 *p = &buf[offset + i * stride];

		if ((p[2] >> 4) >= FT3683_MAX_TOUCHES)
			break;

		ft3683_report_point(ts, p, hires);
	}

	input_mt_sync_frame(ts->input);
	input_sync(ts->input);

	return IRQ_HANDLED;
}

static int ft3683_power_on(struct ft3683_ts *ts)
{
	int error;

	gpiod_set_value_cansleep(ts->reset_gpio, 1);
	usleep_range(1000, 2000);

	error = regulator_enable(ts->avdd);
	if (error)
		return error;

	error = regulator_enable(ts->iovdd);
	if (error) {
		regulator_disable(ts->avdd);
		return error;
	}

	usleep_range(1000, 2000);
	gpiod_set_value_cansleep(ts->reset_gpio, 0);
	msleep(FT3683_RESET_DELAY_MS);

	error = ft3683_wait_ready(ts);
	if (!error)
		error = ft3683_set_report_mode(ts);
	if (error) {
		gpiod_set_value_cansleep(ts->reset_gpio, 1);
		regulator_disable(ts->iovdd);
		regulator_disable(ts->avdd);
		return error;
	}

	ts->powered = true;

	return 0;
}

static void ft3683_power_off(struct ft3683_ts *ts)
{
	if (!ts->powered)
		return;

	/*
	 * Tell the firmware that the host is about to pull reset, so that
	 * it can park the analog front end; otherwise AVDD may overshoot
	 * while reset is held low.
	 */
	ft3683_write_reg(ts, FT3683_REG_HOST_RST_FLAG, 0x01);
	msleep(20);

	gpiod_set_value_cansleep(ts->reset_gpio, 1);
	usleep_range(1000, 2000);

	regulator_disable(ts->avdd);
	regulator_disable(ts->iovdd);
	ts->powered = false;
}

static void ft3683_power_off_action(void *data)
{
	ft3683_power_off(data);
}

static int ft3683_input_open(struct input_dev *input)
{
	struct ft3683_ts *ts = input_get_drvdata(input);

	enable_irq(ts->spi->irq);

	return 0;
}

static void ft3683_input_close(struct input_dev *input)
{
	struct ft3683_ts *ts = input_get_drvdata(input);

	disable_irq(ts->spi->irq);
}

static int ft3683_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	struct ft3683_ts *ts;
	u8 id2 = 0, fw_ver = 0;
	int error;

	if (!spi->irq)
		return dev_err_probe(dev, -EINVAL, "no interrupt\n");

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;

	ts->spi = spi;
	spi_set_drvdata(spi, ts);

	spi->mode = SPI_MODE_0;
	spi->bits_per_word = 8;
	error = spi_setup(spi);
	if (error)
		return dev_err_probe(dev, error, "SPI setup failed\n");

	ts->avdd = devm_regulator_get(dev, "avdd");
	if (IS_ERR(ts->avdd))
		return dev_err_probe(dev, PTR_ERR(ts->avdd),
				     "failed to get avdd supply\n");

	ts->iovdd = devm_regulator_get(dev, "iovdd");
	if (IS_ERR(ts->iovdd))
		return dev_err_probe(dev, PTR_ERR(ts->iovdd),
				     "failed to get iovdd supply\n");

	/* Held in reset until the supplies are up. */
	ts->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ts->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ts->reset_gpio),
				     "failed to get reset GPIO\n");

	error = ft3683_power_on(ts);
	if (error)
		return dev_err_probe(dev, error, "failed to power on\n");

	error = devm_add_action_or_reset(dev, ft3683_power_off_action, ts);
	if (error)
		return error;

	ft3683_read_reg(ts, FT3683_REG_CHIP_ID2, &id2);
	if (id2 != FT3683_CHIP_ID2)
		dev_warn(dev, "unexpected chip id %02x%02x\n",
			 FT3683_CHIP_ID, id2);
	ft3683_read_reg(ts, FT3683_REG_FW_VER, &fw_ver);
	dev_info(dev, "FT%02x%02x, firmware %#04x\n", FT3683_CHIP_ID, id2,
		 fw_ver);

	ts->input = devm_input_allocate_device(dev);
	if (!ts->input)
		return -ENOMEM;

	ts->input->name = "FocalTech FT3683 Touchscreen";
	ts->input->id.bustype = BUS_SPI;
	ts->input->open = ft3683_input_open;
	ts->input->close = ft3683_input_close;
	input_set_drvdata(ts->input, ts);

	input_set_capability(ts->input, EV_ABS, ABS_MT_POSITION_X);
	input_set_capability(ts->input, EV_ABS, ABS_MT_POSITION_Y);
	input_set_abs_params(ts->input, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);

	touchscreen_parse_properties(ts->input, true, &ts->prop);
	if (!ts->prop.max_x || !ts->prop.max_y)
		return dev_err_probe(dev, -EINVAL,
				     "touchscreen-size-x/y are required\n");

	error = input_mt_init_slots(ts->input, FT3683_MAX_TOUCHES,
				    INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED);
	if (error)
		return error;

	error = devm_request_threaded_irq(dev, spi->irq, NULL, ft3683_irq,
					  IRQF_ONESHOT | IRQF_NO_AUTOEN,
					  dev_name(dev), ts);
	if (error)
		return dev_err_probe(dev, error, "failed to request IRQ\n");

	error = input_register_device(ts->input);
	if (error)
		return dev_err_probe(dev, error,
				     "failed to register input device\n");

	return 0;
}

static int ft3683_suspend(struct device *dev)
{
	struct ft3683_ts *ts = dev_get_drvdata(dev);

	guard(mutex)(&ts->input->mutex);

	if (input_device_enabled(ts->input)) {
		disable_irq(ts->spi->irq);
		/* Fingers lifted while powered off would never be reported. */
		ft3683_release_contacts(ts);
	}

	ft3683_power_off(ts);
	pinctrl_pm_select_sleep_state(dev);

	return 0;
}

static int ft3683_resume(struct device *dev)
{
	struct ft3683_ts *ts = dev_get_drvdata(dev);
	int error;

	guard(mutex)(&ts->input->mutex);

	pinctrl_pm_select_default_state(dev);

	/* A single failed power-up would leave the touchscreen dead. */
	error = ft3683_power_on(ts);
	if (error) {
		dev_warn(dev, "power on failed (%d), retrying\n", error);
		error = ft3683_power_on(ts);
	}
	if (error)
		return error;

	if (input_device_enabled(ts->input))
		enable_irq(ts->spi->irq);

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(ft3683_pm_ops, ft3683_suspend, ft3683_resume);

static const struct of_device_id ft3683_of_match[] = {
	{ .compatible = "focaltech,ft3683" },
	{ }
};
MODULE_DEVICE_TABLE(of, ft3683_of_match);

static const struct spi_device_id ft3683_spi_ids[] = {
	{ "ft3683" },
	{ }
};
MODULE_DEVICE_TABLE(spi, ft3683_spi_ids);

static struct spi_driver ft3683_driver = {
	.driver = {
		.name = "focaltech-ft3683",
		.of_match_table = ft3683_of_match,
		.pm = pm_sleep_ptr(&ft3683_pm_ops),
	},
	.probe = ft3683_probe,
	.id_table = ft3683_spi_ids,
};
module_spi_driver(ft3683_driver);

MODULE_DESCRIPTION("FocalTech FT3683 SPI touchscreen driver");
MODULE_LICENSE("GPL");
