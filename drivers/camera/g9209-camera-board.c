// SPDX-License-Identifier: GPL-2.0-only
/*
 * SM-G9209 camera board glue for the existing, size-limited boot DT.
 * The buses, MCLKs and PMIC already exist. Reserve the sensor and its
 * companion as separate I2C clients, never guess a bus number.
 */
#include <dt-bindings/clock/exynos7-clk.h>
#include <linux/clk.h>
#include <linux/crc32.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/gpio/machine.h>
#include <linux/i2c.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/unaligned.h>

#include <linux/platform_device.h>
#include <linux/property.h>

#include "g9209-camera-board.h"

#define COMP_ADDR 0x3d
#define SENSOR_ADDR 0x2d
#define GPD7_MUX 0x13470160
#define REAR_MCLK_MUX_MASK GENMASK(7, 0)
#define REAR_MCLK_MUX 0x22

static struct gpiod_lookup_table rear_gpio_table = {
	.table = {
		GPIO_LOOKUP("gpc0", 5, "sensor-reset", GPIO_ACTIVE_LOW),
		GPIO_LOOKUP("gpc0", 7, "companion-reset", GPIO_ACTIVE_LOW),
		GPIO_LOOKUP("gpc3", 4, "sck", GPIO_ACTIVE_HIGH),
		GPIO_LOOKUP("gpc3", 5, "cs", GPIO_ACTIVE_LOW),
		GPIO_LOOKUP("gpc3", 6, "miso", GPIO_ACTIVE_HIGH),
		GPIO_LOOKUP("gpc3", 7, "mosi", GPIO_ACTIVE_HIGH),
		GPIO_LOOKUP_IDX("gpd7", 0, "mclk", 0, GPIO_ACTIVE_HIGH),
		GPIO_LOOKUP_IDX("gpd7", 1, "mclk", 1, GPIO_ACTIVE_HIGH),
		{ }
	},
};

static const struct {
	const char *name;
	int voltage;
	unsigned int delay_us;
} rear_rails[] = {
	{ "LDO12", 2800000, 2000 },
	{ "LDO11", 2950000, 0 },
	{ "LDO15", 2800000, 0 },
	{ "LDO14", 2800000, 2500 },
	{ "LDO7",  1800000, 0 },
	{ "LDO3",  1200000, 0 },
	{ "LDO4",  1000000, 0 },
	{ "LDO8",  1800000, 0 },
	{ "LDO9",  1800000, 0 },
	{ "LDO2",  1000000, 0 },
	{ "LDO1",   900000, 0 },
	{ "BUCK2",  800000, 0 },
};

struct rear_board {
	struct i2c_client *c2;
	struct i2c_client *vcm;
	struct i2c_client *ois;
	unsigned int position;
	bool servo;
	bool servo_uncertain;
	bool lens_active;
	bool link_ready;
	u32 saved_mux;
	unsigned int rails_on;
	unsigned int clocks_on;
	struct device *dev;
	struct gpio_desc *sensor_reset, *companion_reset;
	struct gpio_desc *sck, *cs, *miso, *mosi;
	struct clk *clks[2];
	struct regulator *rails[ARRAY_SIZE(rear_rails)];
	struct i2c_adapter *i2c;
	void __iomem *mclk_mux;
};

static void comp_spi_xfer(struct rear_board *p, const u8 *tx, u8 *rx, size_t len)
{
	size_t i;
	int bit;

	gpiod_set_value(p->cs, 1);
	udelay(2);
	for (i = 0; i < len; ++i) {
		u8 value = 0;

		for (bit = 7; bit >= 0; --bit) {
			gpiod_set_value(p->mosi, !!(tx[i] & BIT(bit)));
			udelay(1);
			gpiod_set_value(p->sck, 1);
			udelay(1);
			if (rx && gpiod_get_value(p->miso) > 0)
				value |= BIT(bit);
			gpiod_set_value(p->sck, 0);
			udelay(1);
		}
		if (rx)
			rx[i] = value;
	}
	udelay(2);
	gpiod_set_value(p->cs, 0);
	udelay(5);
}

static void comp_spi_write(struct rear_board *p, u16 reg, u16 value)
{
	u8 tx[5] = { 0x02 };

	put_unaligned_be16(reg, tx + 1);
	put_unaligned_be16(value, tx + 3);
	comp_spi_xfer(p, tx, NULL, sizeof(tx));
}

static u16 comp_spi_read(struct rear_board *p, u16 reg)
{
	u8 tx[6] = { 0x03 }, rx[6];

	put_unaligned_be16(reg, tx + 1);
	comp_spi_xfer(p, tx, rx, sizeof(tx));
	return get_unaligned_be16(rx + 4);
}

static int rear_i2c_read(struct rear_board *p, u8 addr, u16 reg)
{
	u8 tx[2], rx[2];
	struct i2c_msg msgs[] = {
		{ .addr = addr, .len = sizeof(tx), .buf = tx },
		{ .addr = addr, .flags = I2C_M_RD, .len = sizeof(rx), .buf = rx },
	};
	int ret;

	put_unaligned_be16(reg, tx);
	ret = i2c_transfer(p->i2c, msgs, ARRAY_SIZE(msgs));
	if (ret != ARRAY_SIZE(msgs))
		return ret < 0 ? ret : -EIO;
	return get_unaligned_be16(rx);
}

static int comp_i2c_write(struct rear_board *p, u16 reg, u16 value)
{
	u8 tx[4];
	struct i2c_msg msg = { .addr = COMP_ADDR, .len = sizeof(tx), .buf = tx };
	int ret;

	put_unaligned_be16(reg, tx);
	put_unaligned_be16(value, tx + 2);
	ret = i2c_transfer(p->i2c, &msg, 1);
	return ret == 1 ? 0 : ret < 0 ? ret : -EIO;
}

static int comp_upload(struct rear_board *p, const struct firmware *fw)
{
	const struct {
		u16 reg;
		u16 value;
	} setup[] = {
		{ 0x0008, 1 },
		{ 0x6428, 8 },
		{ 0x642a, 0 },
	}, crc_cmd[] = {
		{ 0x002c, 0 },
		{ 0x002e, 0 },
		{ 0x001c, 8 },
		{ 0x001e, 0 },
		{ 0x0020, upper_16_bits(fw->size - sizeof(u32)) },
		{ 0x0022, lower_16_bits(fw->size - sizeof(u32)) },
		{ 0x0014, 0x000c },
		{ 0x6806, 1 },
	};
	u8 tx[3 + 256] = { 0x02, 0x6f, 0x12 };
	size_t off;
	u32 len = fw->size - sizeof(u32);
	u32 expected = get_unaligned_le32(fw->data + len);
	u32 received;
	unsigned int retry;
	int ret;

	for (off = 0; off < ARRAY_SIZE(setup); ++off) {
		ret = comp_i2c_write(p, setup[off].reg, setup[off].value);
		if (ret)
			return ret;
		if (off == 0)
			fsleep(1000);
	}
	for (off = 0; off < fw->size; off += 256) {
		size_t count = min_t(size_t, 256, fw->size - off);

		memcpy(tx + 3, fw->data + off, count);
		comp_spi_xfer(p, tx, NULL, 3 + count);
		cond_resched();
	}
	for (off = 0; off < ARRAY_SIZE(crc_cmd); ++off) {
		ret = comp_i2c_write(p, crc_cmd[off].reg, crc_cmd[off].value);
		if (ret)
			return ret;
	}
	for (retry = 0; retry < 400; ++retry) {
		if (!comp_spi_read(p, 0x0014))
			break;
		fsleep(500);
	}
	if (retry == 400) {
		dev_err(p->dev, "companion CRC command stayed %04x, IRQ=%04x, start=%04x, chip=%04x\n",
			comp_spi_read(p, 0x0014), comp_spi_read(p, 0x6806),
			comp_spi_read(p, 0x6014), comp_spi_read(p, 0x0000));
		return -ETIMEDOUT;
	}

	received = (u32)comp_spi_read(p, 0x002c) << 16;
	received |= comp_spi_read(p, 0x002e);
	dev_info(p->dev, "companion SRAM CRC32 %08x expected %08x\n", received, expected);
	if (received != expected)
		return -EILSEQ;

	ret = comp_i2c_write(p, 0x6048, 1);
	if (!ret)
		ret = comp_i2c_write(p, 0, 0xbeef);
	if (!ret)
		ret = comp_i2c_write(p, 0x6014, 1);
	if (ret)
		return ret;
	fsleep(5000);
	if (comp_spi_read(p, 0) != 0x73c2 || comp_spi_read(p, 2) != 0x10b0)
		return -EIO;
	/* No validated per-module M2M calibration is available in bypass mode. */
	return comp_i2c_write(p, 0x0044, 0);
}

static int rear_link_init(struct rear_board *p)
{
	const struct firmware *fw;
	int ret;

	if (comp_spi_read(p, 0) != 0x73c2 || comp_spi_read(p, 2) != 0x00b0 ||
	    rear_i2c_read(p, SENSOR_ADDR, 0) != 0x2102 ||
	    rear_i2c_read(p, SENSOR_ADDR, 2) != 0xf001)
		return -ENODEV;

	ret = request_firmware(&fw, G9209_C2_FW, p->dev);
	if (ret)
		return ret;
	if (fw->size != 200112 ||
	    get_unaligned_le32(fw->data + fw->size - 4) != 0x1c5e8d18 ||
	    (crc32_le(~0U, fw->data, fw->size - 4) ^ ~0U) != 0x1c5e8d18)
		ret = -EBADMSG;
	else
		ret = comp_upload(p, fw);
	release_firmware(fw);
	if (ret)
		return ret;

	/* Only the first eight bytes of the C2 master setfile are registers. */
	comp_spi_write(p, 0x6800, 0);
	comp_spi_write(p, 0x0008, 1);
	fsleep(1000);
	return g9209_c2_set_mode(p, 0);
}

int g9209_board_prepare(struct rear_board *p)
{
	int ret;

	if (p->link_ready)
		return 0;
	ret = rear_link_init(p);
	if (!ret)
		p->link_ready = true;
	return ret;
}

int g9209_c2_set_mode(struct rear_board *p, u8 mode)
{
	int ret;

	if (mode != 0 && mode != 6)
		return -EINVAL;
	comp_spi_write(p, 0x0042, mode);
	comp_spi_write(p, 0x6802, 1);
	fsleep(5000);
	ret = comp_i2c_write(p, 0x003a, 1);
	if (ret)
		return ret;
	ret = rear_i2c_read(p, COMP_ADDR, 0x003a);
	if (ret != 1)
		return ret < 0 ? ret : -EIO;
	return comp_spi_read(p, 0x0042) == mode ? 0 : -EIO;
}

int g9209_c2_stream(struct rear_board *p, bool enable)
{
	return comp_i2c_write(p, 0x6800, enable);
}

static int lens_read(struct i2c_client *client, u16 reg, u8 *buf, u16 len)
{
	u8 address[] = { reg >> 8, reg };
	struct i2c_msg msgs[] = {
		{ .addr = client->addr, .len = 2, .buf = address },
		{ .addr = client->addr, .flags = I2C_M_RD, .len = len, .buf = buf },
	};
	int ret;

	if (client->addr == 0x0c) {
		msgs[0].buf = &address[1];
		msgs[0].len = 1;
	}
	ret = i2c_transfer(client->adapter, msgs, ARRAY_SIZE(msgs));
	return ret == ARRAY_SIZE(msgs) ? 0 : ret < 0 ? ret : -EIO;
}

static int lens_write(struct i2c_client *client, u16 reg, u16 val)
{
	u8 msg[3];

	if (client->addr == 0x0c) {
		msg[0] = reg;
		put_unaligned_be16(val, msg + 1);
	} else {
		put_unaligned_be16(reg, msg);
		msg[2] = val;
	}
	return i2c_transfer_buffer_flags(client, msg, sizeof(msg), 0);
}

static int ois_write(struct rear_board *p, u16 reg, u8 value)
{
	int ret = lens_write(p->ois, reg, value);

	return ret == 3 ? 0 : ret < 0 ? ret : -EIO;
}

static int g9209_ois_stop(struct rear_board *p)
{
	unsigned int i;
	u8 status;
	int ret;

	/* An interrupted write can reach the actuator even if the adapter
	 * reports an error. Teardown must retry until idle is confirmed.
	 */
	p->servo_uncertain = true;
	ret = ois_write(p, 0, 0);
	if (ret)
		return ret;
	for (i = 0; i < 20; ++i) {
		fsleep(10000);
		ret = lens_read(p->ois, 1, &status, 1);
		if (ret)
			return ret;
		if (status == 1) {
			p->servo = false;
			p->servo_uncertain = false;
			return 0;
		}
	}
	return -ETIMEDOUT;
}

int g9209_ois_enable(struct rear_board *p, bool enable)
{
	u8 data[2];
	int ret;

	if (p->servo_uncertain) {
		ret = g9209_ois_stop(p);
		if (ret)
			return ret;
	}
	if (enable == p->servo)
		return 0;
	if (!enable)
		return g9209_ois_stop(p);

	ret = lens_read(p->ois, 0x00fc, data, sizeof(data));
	if (ret)
		return ret;
	if (data[0] != 0x93 || data[1] != 0x1c)
		return -ENODEV;
	/* Match the vendor's fimc_is_ois_enable() on the Rumba. */
	ret = ois_write(p, 0x0002, 0);
	if (ret)
		return ret;
	p->servo_uncertain = true;
	ret = ois_write(p, 0, 1);
	if (!ret) {
		fsleep(20000);
		ret = lens_read(p->ois, 0, data, sizeof(data));
		if (!ret && data[0] != 1)
			ret = -EIO;
	}
	if (ret) {
		g9209_ois_stop(p);
		return ret;
	}
	p->servo = true;
	p->servo_uncertain = false;
	return 0;
}

int g9209_focus(struct rear_board *p, unsigned int position)
{
	u8 data[2];
	int ret;

	if (position > 511)
		return -ERANGE;
	if (!p->lens_active && !position)
		return 0;
	if (!p->lens_active) {
		u8 status;

		ret = lens_read(p->vcm, 0x02, &status, 1);
		if (ret)
			return ret;
		if (status != 0x40 && status != 0)
			return -ENODEV;
		ret = i2c_smbus_write_byte_data(p->vcm, 0x02, 0);
		if (ret)
			return ret;
		p->lens_active = true;
	}

	/* AK7345 uses 9-bit left-aligned positions. Ramp in 16-step moves. */
	while (position != p->position) {
		int delta = clamp((int)position - (int)p->position, -16, 16);
		unsigned int next = p->position + delta;

		ret = lens_write(p->vcm, 0, next << 7);
		if (ret != 3)
			return ret < 0 ? ret : -EIO;
		p->position = next;
		fsleep(1000);
	}

	/* Check the command register, not a physical position estimate. */
	ret = lens_read(p->vcm, 0, data, sizeof(data));
	if (ret)
		return ret;
	return get_unaligned_be16(data) >> 7 == position ? 0 : -EIO;
}

int g9209_lens_test(struct rear_board *p)
{
	const u16 positions[] = { 16, 32, 0 };
	u8 data[2];
	unsigned int i;
	int ret, park, off;

	ret = g9209_ois_enable(p, true);
	if (ret)
		return ret;
	fsleep(20000);
	ret = lens_read(p->ois, 0, data, sizeof(data));
	if (ret)
		goto stop;
	if (data[0] != 1) {
		ret = -EIO;
		goto stop;
	}
	dev_info(p->dev, "Rumba servo enabled, status %#x\n", data[1]);
	for (i = 0; i < ARRAY_SIZE(positions); ++i) {
		ret = g9209_focus(p, positions[i]);
		if (ret)
			goto stop;
		fsleep(10000);
		ret = lens_read(p->vcm, 0, data, sizeof(data));
		if (ret)
			goto stop;
		if (get_unaligned_be16(data) >> 7 != positions[i]) {
			ret = -EIO;
			goto stop;
		}
		dev_info(p->dev, "AK7345 position register %u\n", positions[i]);
	}
stop:
	park = g9209_focus(p, 0);
	off = g9209_ois_enable(p, false);
	if (!off)
		dev_info(p->dev, "Rumba servo disabled, idle confirmed\n");
	return ret ?: park ?: off;
}

static void rear_clk_put(void *clk)
{
	clk_put(clk);
}

static int rear_get_resources(struct rear_board *p)
{
	struct device_node *node;
	struct i2c_client *pmic;
	struct regmap *pmic_map;
	struct of_phandle_args clock = { .args_count = 1 };
	struct gpio_desc *pin;
	size_t i;
	int ret = 0;

	p->sensor_reset = devm_gpiod_get(p->dev, "sensor-reset", GPIOD_OUT_HIGH);
	p->companion_reset = devm_gpiod_get(p->dev, "companion-reset", GPIOD_OUT_HIGH);
	p->sck = devm_gpiod_get(p->dev, "sck", GPIOD_IN);
	p->cs = devm_gpiod_get(p->dev, "cs", GPIOD_IN);
	p->miso = devm_gpiod_get(p->dev, "miso", GPIOD_IN);
	p->mosi = devm_gpiod_get(p->dev, "mosi", GPIOD_IN);
	if (IS_ERR(p->sensor_reset) || IS_ERR(p->companion_reset) ||
	    IS_ERR(p->sck) || IS_ERR(p->cs) || IS_ERR(p->miso) || IS_ERR(p->mosi))
		return -ENXIO;

	for (i = 0; i < ARRAY_SIZE(p->clks); ++i) {
		pin = devm_gpiod_get_index(p->dev, "mclk", i, GPIOD_ASIS);
		if (IS_ERR(pin))
			return PTR_ERR(pin);
	}

	node = of_find_compatible_node(NULL, NULL, "samsung,s2mpb02");
	if (!node)
		return -ENODEV;
	pmic = of_find_i2c_device_by_node(node);
	of_node_put(node);
	if (!pmic)
		return -EPROBE_DEFER;
	pmic_map = dev_get_regmap(&pmic->dev, NULL);

	for (i = 0; i < ARRAY_SIZE(rear_rails); ++i) {
		p->rails[i] = devm_regulator_get_optional(p->dev, rear_rails[i].name);
		if (IS_ERR(p->rails[i])) {
			ret = PTR_ERR(p->rails[i]);
			break;
		}
		if (!pmic_map || regulator_get_regmap(p->rails[i]) != pmic_map ||
		    regulator_get_voltage(p->rails[i]) != rear_rails[i].voltage) {
			dev_err(p->dev, "unexpected regulator or voltage for %s\n",
				rear_rails[i].name);
			ret = -EINVAL;
			break;
		}
	}
	put_device(&pmic->dev);
	if (ret)
		return ret;

	clock.np = of_find_compatible_node(NULL, NULL, "samsung,exynos7-clock-top0");
	if (!clock.np)
		return -ENODEV;
	for (i = 0; i < ARRAY_SIZE(p->clks); ++i) {
		clock.args[0] = i == 0 ? CLK_SCLK_ISP_SENSOR0 : CLK_SCLK_ISP_SENSOR1;
		p->clks[i] = of_clk_get_from_provider(&clock);
		if (IS_ERR(p->clks[i])) {
			ret = PTR_ERR(p->clks[i]);
			break;
		}
		ret = devm_add_action_or_reset(p->dev, rear_clk_put, p->clks[i]);
		if (ret)
			break;
		if (clk_get_rate(p->clks[i]) != 24000000) {
			ret = -ERANGE;
			break;
		}
	}
	of_node_put(clock.np);
	return ret;
}


static void rear_remove_gpio_table(void *data)
{
	gpiod_remove_lookup_table(data);
}

struct rear_board *g9209_board_get(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct i2c_adapter *lens;
	struct device_node *node;
	struct rear_board *p;
	int ret;

	p = devm_kzalloc(dev, sizeof(*p), GFP_KERNEL);
	if (!p)
		return ERR_PTR(-ENOMEM);
	p->dev = dev;
	p->i2c = client->adapter;
	p->c2 = devm_i2c_new_dummy_device(dev, p->i2c, COMP_ADDR);
	if (IS_ERR(p->c2))
		return ERR_CAST(p->c2);
	node = of_find_node_by_path("/i2c-camera-lens");
	if (!node)
		return ERR_PTR(-ENODEV);
	lens = of_get_i2c_adapter_by_node(node);
	of_node_put(node);
	if (!lens)
		return ERR_PTR(-EPROBE_DEFER);
	p->vcm = devm_i2c_new_dummy_device(dev, lens, 0x0c);
	p->ois = devm_i2c_new_dummy_device(dev, lens, 0x24);
	i2c_put_adapter(lens);
	if (IS_ERR(p->vcm))
		return ERR_CAST(p->vcm);
	if (IS_ERR(p->ois))
		return ERR_CAST(p->ois);

	p->mclk_mux = devm_ioremap(dev, GPD7_MUX, sizeof(u32));
	if (!p->mclk_mux)
		return ERR_PTR(-ENOMEM);
	rear_gpio_table.dev_id = dev_name(dev);
	gpiod_add_lookup_table(&rear_gpio_table);
	ret = devm_add_action_or_reset(dev, rear_remove_gpio_table, &rear_gpio_table);
	if (ret)
		return ERR_PTR(ret);
	ret = rear_get_resources(p);
	return ret ? ERR_PTR(ret) : p;
}

void g9209_board_power_off(struct rear_board *p)
{
	u32 value;

	if (p->lens_active && g9209_focus(p, 0))
		dev_warn(p->dev, "could not park AK7345 before power off\n");
	if ((p->servo || p->servo_uncertain) && g9209_ois_enable(p, false))
		dev_warn(p->dev, "could not confirm Rumba idle before power off\n");
	p->servo = false;
	p->servo_uncertain = false;
	p->lens_active = false;
	p->link_ready = false;
	p->position = 0;

	gpiod_set_value(p->sensor_reset, 1);
	gpiod_set_value(p->companion_reset, 1);
	while (p->clocks_on)
		clk_disable_unprepare(p->clks[--p->clocks_on]);
	value = (readl(p->mclk_mux) & ~REAR_MCLK_MUX_MASK) |
		(p->saved_mux & REAR_MCLK_MUX_MASK);
	writel(value, p->mclk_mux);
	gpiod_direction_input(p->cs);
	gpiod_direction_input(p->mosi);
	gpiod_direction_input(p->sck);
	while (p->rails_on)
		regulator_disable(p->rails[--p->rails_on]);
}

int g9209_board_power_on(struct rear_board *p)
{
	int ret;
	u32 value;

	p->saved_mux = readl(p->mclk_mux);
	for (; p->rails_on < ARRAY_SIZE(rear_rails); ++p->rails_on) {
		ret = regulator_enable(p->rails[p->rails_on]);
		if (ret)
			goto failed;
		if (rear_rails[p->rails_on].delay_us)
			fsleep(rear_rails[p->rails_on].delay_us);
	}

	ret = gpiod_direction_output(p->sck, 0);
	if (!ret)
		ret = gpiod_direction_output(p->mosi, 0);
	if (!ret)
		ret = gpiod_direction_output(p->cs, 0);
	if (ret)
		goto failed;

	value = (p->saved_mux & ~REAR_MCLK_MUX_MASK) | REAR_MCLK_MUX;
	writel(value, p->mclk_mux);
	for (; p->clocks_on < ARRAY_SIZE(p->clks); ++p->clocks_on) {
		ret = clk_prepare_enable(p->clks[p->clocks_on]);
		if (ret)
			goto failed;
	}

	fsleep(2000);
	gpiod_set_value(p->companion_reset, 0);
	fsleep(300);
	gpiod_set_value(p->sensor_reset, 0);
	fsleep(2000);
	/* A runtime PM resume alone must not trigger a firmware upload. */
	return 0;
failed:
	g9209_board_power_off(p);
	return ret;
}

static void unregister_capture(void *data)
{
	platform_device_unregister(data);
}

/* Registering a device succeeds even if its synchronous probe fails. */
static int rear_check_binding(struct device *dev)
{
	bool bound;

	device_lock(dev);
	bound = device_is_bound(dev);
	device_unlock(dev);
	if (!bound)
		return dev_err_probe(dev, -ENODEV, "no driver bound after probe\n");
	return 0;
}

int g9209_register_receiver(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct resource resources[] = {
		DEFINE_RES_MEM(0x14020000, SZ_4K),
		DEFINE_RES_MEM(0x14000000, SZ_4K),
	};
	struct platform_device *pdev;
	int bus = client->adapter->nr;
	int ret;

	/* A child of the sensor would resume it merely by probing the receiver. */
	pdev = platform_device_register_resndata(&client->adapter->dev, "exynos7420-cam", 0,
						resources, ARRAY_SIZE(resources), &bus, sizeof(bus));
	if (IS_ERR(pdev))
		return PTR_ERR(pdev);
	ret = rear_check_binding(&pdev->dev);
	if (ret) {
		platform_device_unregister(pdev);
		return ret;
	}
	return devm_add_action_or_reset(dev, unregister_capture, pdev);
}

/* Android reports clockwise 90 degrees for the rear module. V4L2 uses CCW. */
static const struct property_entry sensor_properties[] = {
	PROPERTY_ENTRY_U32("orientation", 1),
	PROPERTY_ENTRY_U32("rotation", 270),
	{ }
};

static const struct software_node sensor_node = {
	.name = "g9209-rear-sensor",
	.properties = sensor_properties,
};

static struct i2c_client *sensor_client;

static int __init g9209_rear_init(void)
{
	struct i2c_board_info info = {
		I2C_BOARD_INFO("s5k2p2", SENSOR_ADDR),
		.swnode = &sensor_node,
	};
	struct device_node *node;
	struct i2c_adapter *adapter;
	const char *model;
	int ret;

	if (of_property_read_string(of_root, "model", &model) ||
	    strcmp(model, "Samsung Galaxy S6 (SM-G9209 / zeroflte)"))
		return -ENODEV;
	node = of_find_node_by_path("/i2c-camera-rear");
	if (!node)
		return -ENODEV;
	adapter = of_get_i2c_adapter_by_node(node);
	of_node_put(node);
	if (!adapter)
		return -ENODEV;
	ret = software_node_register(&sensor_node);
	if (ret)
		goto put_bus;
	ret = i2c_add_driver(&s5k2p2_driver);
	if (!ret) {
		sensor_client = i2c_new_client_device(adapter, &info);
		if (IS_ERR(sensor_client))
			ret = PTR_ERR(sensor_client);
		else {
			ret = rear_check_binding(&sensor_client->dev);
			if (ret)
				i2c_unregister_device(sensor_client);
		}
		if (ret)
			i2c_del_driver(&s5k2p2_driver);
	}
	if (ret)
		software_node_unregister(&sensor_node);
put_bus:
	i2c_put_adapter(adapter);
	return ret;
}

static void __exit g9209_rear_exit(void)
{
	i2c_unregister_device(sensor_client);
	i2c_del_driver(&s5k2p2_driver);
	software_node_unregister(&sensor_node);
}
module_init(g9209_rear_init);
module_exit(g9209_rear_exit);

MODULE_FIRMWARE(G9209_C2_FW);
MODULE_FIRMWARE(G9209_F0_BIN);
MODULE_FIRMWARE(G9209_F0_FULL);
MODULE_DESCRIPTION("SM-G9209 S5K2P2 and S5C73C2 rear camera");
MODULE_LICENSE("GPL");
