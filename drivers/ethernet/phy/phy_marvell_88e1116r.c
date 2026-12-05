/*
 * Copyright (c) 2026 Ozan Ağma
 *
 * Based on phy_mii.c, which is:
 * Copyright (c) 2021 IP-Logix Inc.
 * Copyright 2022 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT marvell_88e1116r

#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/mdio.h>
#include <zephyr/net/phy.h>
#include <zephyr/net/mii.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(phy_marvell_88e1116r, CONFIG_PHY_LOG_LEVEL);

#include "phy_mii.h"

#define MARVELL_88E1116R_PHY_ID 0x01410E40U
#define MARVELL_PHY_ID_MASK     0xFFFFFFF0U

/* Page select register, present on every page */
#define MARVELL_PAGE_REG         22U
#define MARVELL_PAGE_COPPER      0U
#define MARVELL_PAGE_MAC_CONTROL 2U

/* MAC specific control register (page 2) */
#define MARVELL_MSCR_REG        21U
#define MARVELL_MSCR_RX_DELAY   BIT(5)
#define MARVELL_MSCR_TX_DELAY   BIT(4)
#define MARVELL_MSCR_DELAY_MASK (MARVELL_MSCR_RX_DELAY | MARVELL_MSCR_TX_DELAY)

/* Offset to align capabilities bits of 1000BASE-T Control and Status regs */
#define MII_1KSTSR_OFFSET 2

#define MII_INVALID_PHY_ID UINT32_MAX

/* How often to poll auto-negotiation status while waiting for it to complete */
#define MII_AUTONEG_POLL_INTERVAL_MS 100

/* Values of the "marvell,rgmii-delay" enum, in binding order */
enum marvell_88e1116r_rgmii_delay {
	MARVELL_88E1116R_RGMII_DELAY_NONE,
	MARVELL_88E1116R_RGMII_DELAY_ID,
	MARVELL_88E1116R_RGMII_DELAY_RXID,
	MARVELL_88E1116R_RGMII_DELAY_TXID,
	/* Property absent: keep the reset value */
	MARVELL_88E1116R_RGMII_DELAY_KEEP,
};

struct marvell_88e1116r_config {
	uint8_t phy_addr;
	enum phy_link_speed default_speeds;
	enum marvell_88e1116r_rgmii_delay rgmii_delay;
	const struct device *const mdio;
};

struct marvell_88e1116r_data {
	const struct device *dev;
	phy_callback_t cb;
	void *cb_data;
	struct phy_link_state state;
	struct k_mutex mutex;
	struct k_work_delayable monitor_work;
	bool gigabit_supported;
	bool autoneg_in_progress;
	k_timepoint_t autoneg_timeout;
};

static void invoke_link_cb(const struct device *dev);

static int check_autonegotiation_completion(const struct device *dev);

static inline int reg_read(const struct device *dev, uint16_t reg_addr, uint16_t *value)
{
	const struct marvell_88e1116r_config *const cfg = dev->config;

	return mdio_read(cfg->mdio, cfg->phy_addr, reg_addr, value);
}

static inline int reg_write(const struct device *dev, uint16_t reg_addr, uint16_t value)
{
	const struct marvell_88e1116r_config *const cfg = dev->config;

	return mdio_write(cfg->mdio, cfg->phy_addr, reg_addr, value);
}

static int read_gigabit_supported_flag(const struct device *dev, bool *supported)
{
	uint16_t bmsr_reg;
	uint16_t estat_reg;

	if (reg_read(dev, MII_BMSR, &bmsr_reg) < 0) {
		return -EIO;
	}

	if ((bmsr_reg & MII_BMSR_EXTEND_STATUS) != 0U) {
		if (reg_read(dev, MII_ESTAT, &estat_reg) < 0) {
			return -EIO;
		}

		if ((estat_reg & (MII_ESTAT_1000BASE_T_HALF | MII_ESTAT_1000BASE_T_FULL)) != 0U) {
			*supported = true;
			return 0;
		}
	}

	*supported = false;
	return 0;
}

static int soft_reset(const struct device *dev)
{
	uint32_t timeout = 12U;
	uint16_t value;

	if (reg_read(dev, MII_BMCR, &value) < 0) {
		return -EIO;
	}

	/* The PHY applies the other BMCR bits written together with the reset
	 * bit, so keep them, but leave power down and isolation.
	 */
	value &= ~(MII_BMCR_POWER_DOWN | MII_BMCR_ISOLATE);
	if (reg_write(dev, MII_BMCR, value | MII_BMCR_RESET) < 0) {
		return -EIO;
	}

	/* Wait up to 0.6s for the reset sequence to finish. According to
	 * IEEE 802.3, Section 2, Subsection 22.2.4.1.1 a PHY reset may take
	 * up to 0.5 s.
	 */
	do {
		if (timeout-- == 0U) {
			return -ETIMEDOUT;
		}

		k_sleep(K_MSEC(50));

		if (reg_read(dev, MII_BMCR, &value) < 0) {
			return -EIO;
		}
	} while ((value & MII_BMCR_RESET) != 0U);

	return 0;
}

static int get_id(const struct device *dev, uint32_t *phy_id)
{
	uint16_t value;

	if (reg_read(dev, MII_PHYID1R, &value) < 0) {
		return -EIO;
	}

	*phy_id = value << 16;

	if (reg_read(dev, MII_PHYID2R, &value) < 0) {
		return -EIO;
	}

	*phy_id |= value;

	return 0;
}

static int cfg_rgmii_delay(const struct device *dev, bool *changed)
{
	const struct marvell_88e1116r_config *const cfg = dev->config;
	uint16_t delay;
	uint16_t mscr;
	int ret;

	*changed = false;

	switch (cfg->rgmii_delay) {
	case MARVELL_88E1116R_RGMII_DELAY_NONE:
		delay = 0U;
		break;
	case MARVELL_88E1116R_RGMII_DELAY_ID:
		delay = MARVELL_MSCR_RX_DELAY | MARVELL_MSCR_TX_DELAY;
		break;
	case MARVELL_88E1116R_RGMII_DELAY_RXID:
		delay = MARVELL_MSCR_RX_DELAY;
		break;
	case MARVELL_88E1116R_RGMII_DELAY_TXID:
		delay = MARVELL_MSCR_TX_DELAY;
		break;
	default:
		return 0;
	}

	if (reg_write(dev, MARVELL_PAGE_REG, MARVELL_PAGE_MAC_CONTROL) < 0) {
		return -EIO;
	}

	ret = reg_read(dev, MARVELL_MSCR_REG, &mscr);
	if ((ret == 0) && ((mscr & MARVELL_MSCR_DELAY_MASK) != delay)) {
		mscr = (mscr & ~MARVELL_MSCR_DELAY_MASK) | delay;
		ret = reg_write(dev, MARVELL_MSCR_REG, mscr);
		*changed = (ret == 0);
	}

	/* The IEEE registers are on the copper page */
	if (reg_write(dev, MARVELL_PAGE_REG, MARVELL_PAGE_COPPER) < 0) {
		return -EIO;
	}

	return (ret < 0) ? -EIO : 0;
}

static int update_link_state(const struct device *dev)
{
	const struct marvell_88e1116r_config *const cfg = dev->config;
	struct marvell_88e1116r_data *const data = dev->data;
	bool link_up;

	uint16_t bmsr_reg = 0;

	if (reg_read(dev, MII_BMSR, &bmsr_reg) < 0) {
		return -EIO;
	}

	link_up = IS_BIT_SET(bmsr_reg, MII_BMSR_LINK_STATUS_BIT);
	/* If link is down, we can stop here. */
	if (!link_up) {
		data->state.speed = 0;
		if (link_up != data->state.is_up) {
			data->state.is_up = false;
			LOG_INF("PHY (%d) is down", cfg->phy_addr);
			return 0;
		}
		return -EAGAIN;
	}

	/* If the link was already up last time we checked, the link state has
	 * not changed. If the link was down, check the auto-negotiation result.
	 */
	if (data->state.is_up) {
		return -EAGAIN;
	}

	data->state.is_up = true;

	LOG_DBG("PHY (%d) Starting MII PHY auto-negotiate sequence", cfg->phy_addr);

	data->autoneg_timeout = sys_timepoint_calc(K_MSEC(CONFIG_PHY_AUTONEG_TIMEOUT_MS));

	return check_autonegotiation_completion(dev);
}

static int check_autonegotiation_completion(const struct device *dev)
{
	const struct marvell_88e1116r_config *const cfg = dev->config;
	struct marvell_88e1116r_data *const data = dev->data;

	uint16_t anar_reg = 0;
	uint16_t bmsr_reg = 0;
	uint16_t anlpar_reg = 0;
	uint16_t c1kt_reg = 0;
	uint16_t s1kt_reg = 0;

	if (reg_read(dev, MII_BMSR, &bmsr_reg) < 0) {
		return -EIO;
	}

	if (!IS_BIT_SET(bmsr_reg, MII_BMSR_AUTONEG_COMPLETE_BIT)) {
		if (sys_timepoint_expired(data->autoneg_timeout)) {
			LOG_DBG("PHY (%d) auto-negotiate timeout", cfg->phy_addr);
			return -ETIMEDOUT;
		}
		return -EINPROGRESS;
	}

	/* Link status bit is latched low, so read it again to get current status */
	if (unlikely(!IS_BIT_SET(bmsr_reg, MII_BMSR_LINK_STATUS_BIT))) {
		/* Second read, clears the latched bits and gives the correct status */
		if (reg_read(dev, MII_BMSR, &bmsr_reg) < 0) {
			return -EIO;
		}

		if (!IS_BIT_SET(bmsr_reg, MII_BMSR_LINK_STATUS_BIT)) {
			return -EAGAIN;
		}
	}

	LOG_DBG("PHY (%d) auto-negotiate sequence completed", cfg->phy_addr);

	/* Read PHY default advertising parameters */
	if (reg_read(dev, MII_ANAR, &anar_reg) < 0) {
		return -EIO;
	}

	/* Read peer device capability */
	if (reg_read(dev, MII_ANLPAR, &anlpar_reg) < 0) {
		return -EIO;
	}

	if (data->gigabit_supported) {
		if (reg_read(dev, MII_1KTCR, &c1kt_reg) < 0) {
			return -EIO;
		}
		if (reg_read(dev, MII_1KSTSR, &s1kt_reg) < 0) {
			return -EIO;
		}
		s1kt_reg = (uint16_t)(s1kt_reg >> MII_1KSTSR_OFFSET);
	}

	if (data->gigabit_supported && ((c1kt_reg & s1kt_reg & MII_ADVERTISE_1000_FULL) != 0U)) {
		data->state.speed = LINK_FULL_1000BASE;
	} else if (data->gigabit_supported &&
		   ((c1kt_reg & s1kt_reg & MII_ADVERTISE_1000_HALF) != 0U)) {
		data->state.speed = LINK_HALF_1000BASE;
	} else if ((anar_reg & anlpar_reg & MII_ADVERTISE_100_FULL) != 0U) {
		data->state.speed = LINK_FULL_100BASE;
	} else if ((anar_reg & anlpar_reg & MII_ADVERTISE_100_HALF) != 0U) {
		data->state.speed = LINK_HALF_100BASE;
	} else if ((anar_reg & anlpar_reg & MII_ADVERTISE_10_FULL) != 0U) {
		data->state.speed = LINK_FULL_10BASE;
	} else {
		data->state.speed = LINK_HALF_10BASE;
	}

	data->state.is_up = true;

	LOG_INF("PHY (%d) Link speed %s Mb, %s duplex", cfg->phy_addr,
		PHY_LINK_IS_SPEED_1000M(data->state.speed)
			? "1000"
			: (PHY_LINK_IS_SPEED_100M(data->state.speed) ? "100" : "10"),
		PHY_LINK_IS_FULL_DUPLEX(data->state.speed) ? "full" : "half");

	return 0;
}

static void monitor_work_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct marvell_88e1116r_data *const data =
		CONTAINER_OF(dwork, struct marvell_88e1116r_data, monitor_work);
	const struct device *dev = data->dev;

	DEVICE_DT_INST_ASSUME_ANY(dev);

	int rc;

	if (k_mutex_lock(&data->mutex, K_NO_WAIT) == 0) {
		if (data->autoneg_in_progress) {
			rc = check_autonegotiation_completion(dev);
		} else {
			/* If autonegotiation is not in progress, just update the link state */
			rc = update_link_state(dev);
		}

		data->autoneg_in_progress = (rc == -EINPROGRESS);

		/* If link state has changed and a callback is set, invoke callback */
		if (rc == 0) {
			invoke_link_cb(dev);
		}

		k_mutex_unlock(&data->mutex);
	}

	k_work_reschedule(&data->monitor_work, data->autoneg_in_progress
						       ? K_MSEC(MII_AUTONEG_POLL_INTERVAL_MS)
						       : K_MSEC(CONFIG_PHY_MONITOR_PERIOD));
}

static int phy_marvell_88e1116r_read(const struct device *dev, uint16_t reg_addr, uint32_t *data)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	/* Make sure excessive bits 16-31 are reset */
	*data = 0U;

	return reg_read(dev, reg_addr, (uint16_t *)data);
}

static int phy_marvell_88e1116r_write(const struct device *dev, uint16_t reg_addr, uint32_t data)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	return reg_write(dev, reg_addr, (uint16_t)data);
}

static int phy_marvell_88e1116r_cfg_link(const struct device *dev, enum phy_link_speed adv_speeds,
					 enum phy_cfg_link_flag flags)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct marvell_88e1116r_data *const data = dev->data;
	const struct marvell_88e1116r_config *const cfg = dev->config;
	int ret;

	if ((flags & PHY_FLAG_AUTO_NEGOTIATION_DISABLED) != 0U) {
		LOG_ERR("Disabling auto-negotiation is not supported by this driver");
		return -ENOTSUP;
	}

	k_mutex_lock(&data->mutex, K_FOREVER);

	ret = phy_mii_cfg_link_autoneg(dev, adv_speeds, data->gigabit_supported);
	if (ret >= 0) {
		LOG_DBG("PHY (%d) Starting MII PHY auto-negotiate sequence", cfg->phy_addr);
		data->autoneg_in_progress = true;
		data->autoneg_timeout = sys_timepoint_calc(K_MSEC(CONFIG_PHY_AUTONEG_TIMEOUT_MS));
		k_work_reschedule(&data->monitor_work, K_MSEC(MII_AUTONEG_POLL_INTERVAL_MS));
	} else if (ret == -EALREADY) {
		LOG_DBG("PHY (%d) Link already configured", cfg->phy_addr);
	}

	k_mutex_unlock(&data->mutex);

	return ret;
}

static int phy_marvell_88e1116r_get_link(const struct device *dev, struct phy_link_state *state)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct marvell_88e1116r_data *const data = dev->data;

	k_mutex_lock(&data->mutex, K_FOREVER);

	memcpy(state, &data->state, sizeof(struct phy_link_state));

	if (state->speed == 0) {
		/* If speed is 0, then link is also down, happens when autonegotiation is in
		 * progress
		 */
		state->is_up = false;
	}

	k_mutex_unlock(&data->mutex);

	return 0;
}

static void invoke_link_cb(const struct device *dev)
{
	struct marvell_88e1116r_data *const data = dev->data;
	struct phy_link_state state;

	if (data->cb == NULL) {
		return;
	}

	phy_marvell_88e1116r_get_link(dev, &state);

	data->cb(dev, &state, data->cb_data);
}

static int phy_marvell_88e1116r_link_cb_set(const struct device *dev, phy_callback_t cb,
					    void *user_data)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct marvell_88e1116r_data *const data = dev->data;

	data->cb = cb;
	data->cb_data = user_data;

	/* Immediately invoke the callback to notify the caller of the current link status */
	invoke_link_cb(dev);

	return 0;
}

static int phy_marvell_88e1116r_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct marvell_88e1116r_config *const cfg = dev->config;
	struct marvell_88e1116r_data *const data = dev->data;
	uint32_t phy_id;
	bool changed;
	int ret;

	data->dev = dev;

	k_mutex_init(&data->mutex);

	ret = soft_reset(dev);
	if (ret < 0) {
		LOG_ERR("Failed to reset PHY (%d): %d", cfg->phy_addr, ret);
		return ret;
	}

	ret = get_id(dev, &phy_id);
	if (ret < 0) {
		LOG_ERR("Failed to read PHY (%d) ID: %d", cfg->phy_addr, ret);
		return ret;
	}

	if (phy_id == MII_INVALID_PHY_ID) {
		LOG_ERR("No PHY found at address %d", cfg->phy_addr);
		return -ENODEV;
	}

	if ((phy_id & MARVELL_PHY_ID_MASK) != MARVELL_88E1116R_PHY_ID) {
		LOG_WRN("PHY (%d) ID %X is not a Marvell 88E1116R", cfg->phy_addr, phy_id);
	} else {
		LOG_INF("PHY (%d) ID %X", cfg->phy_addr, phy_id);
	}

	ret = cfg_rgmii_delay(dev, &changed);
	if (ret < 0) {
		LOG_ERR("Failed to set the RGMII delays of PHY (%d): %d", cfg->phy_addr, ret);
		return ret;
	}

	/* New RGMII delays only take effect after a software reset */
	if (changed) {
		ret = soft_reset(dev);
		if (ret < 0) {
			LOG_ERR("Failed to reset PHY (%d): %d", cfg->phy_addr, ret);
			return ret;
		}
	}

	ret = read_gigabit_supported_flag(dev, &data->gigabit_supported);
	if (ret < 0) {
		LOG_ERR("Failed to read PHY capabilities: %d", ret);
		return ret;
	}

	k_work_init_delayable(&data->monitor_work, monitor_work_handler);

	/* Advertise default speeds */
	ret = phy_marvell_88e1116r_cfg_link(dev, cfg->default_speeds, 0);
	if (ret == -EALREADY) {
		data->autoneg_in_progress = true;
		data->autoneg_timeout = sys_timepoint_calc(K_MSEC(CONFIG_PHY_AUTONEG_TIMEOUT_MS));
	}

	/* Schedule the monitor work, if not already scheduled by the link configuration */
	k_work_schedule(&data->monitor_work, K_NO_WAIT);

	return 0;
}

static DEVICE_API(ethphy, phy_marvell_88e1116r_api) = {
	.get_link = phy_marvell_88e1116r_get_link,
	.link_cb_set = phy_marvell_88e1116r_link_cb_set,
	.cfg_link = phy_marvell_88e1116r_cfg_link,
	.read = phy_marvell_88e1116r_read,
	.write = phy_marvell_88e1116r_write,
};

#define PHY_MARVELL_88E1116R_DEVICE(n)                                                             \
	BUILD_ASSERT(PHY_INST_GENERATE_DEFAULT_SPEEDS(n) != 0,                                     \
		     "At least one valid speed must be configured for this driver");               \
                                                                                                   \
	static const struct marvell_88e1116r_config marvell_88e1116r_config_##n = {                \
		.phy_addr = DT_INST_REG_ADDR(n),                                                   \
		.default_speeds = PHY_INST_GENERATE_DEFAULT_SPEEDS(n),                             \
		.rgmii_delay = DT_INST_ENUM_IDX_OR(n, marvell_rgmii_delay,                         \
						   MARVELL_88E1116R_RGMII_DELAY_KEEP),             \
		.mdio = DEVICE_DT_GET(DT_INST_BUS(n)),                                             \
	};                                                                                         \
                                                                                                   \
	static struct marvell_88e1116r_data marvell_88e1116r_data_##n;                             \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, &phy_marvell_88e1116r_init, NULL, &marvell_88e1116r_data_##n,     \
			      &marvell_88e1116r_config_##n, POST_KERNEL, CONFIG_PHY_INIT_PRIORITY, \
			      &phy_marvell_88e1116r_api);

DT_INST_FOREACH_STATUS_OKAY(PHY_MARVELL_88E1116R_DEVICE)
