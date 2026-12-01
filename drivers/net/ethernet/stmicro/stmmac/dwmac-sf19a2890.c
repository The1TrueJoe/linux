// SPDX-License-Identifier: GPL-2.0-only
/*
 * Siflower SF19A2890 GMAC glue
 *
 * The SF19A2890 has a DWMAC 3.73a. Its interface type and RGMII clock delays
 * are set in a register block of its own.
 *
 * Based on the driver by Chuanhong Guo <gch981213@gmail.com>.
 */

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/hex.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/nvmem-consumer.h>
#include <linux/of.h>
#include <linux/phy.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/stmmac.h>

#include "stmmac_platform.h"

/* GMAC configuration block */
#define SF19A2890_GMAC_MISC		0x0
#define  SF19A2890_PHY_INTF_SEL		GENMASK(2, 0)
#define SF19A2890_GMAC_TX_DELAY		0x4
#define SF19A2890_GMAC_RX_DELAY		0x8
#define SF19A2890_GMAC_RX_DELAY_EN	0xc
#define  SF19A2890_RX_DELAY_EN		BIT(0)

/* The factory calibration: four hex digits, the TX setting and then RX */
#define SF19A2890_DELAY_CAL_LEN		4

struct sf19a2890_gmac {
	void __iomem *cfg;
};

static int sf19a2890_gmac_set_phy_intf_sel(void *bsp_priv, u8 phy_intf_sel)
{
	struct sf19a2890_gmac *gmac = bsp_priv;
	u32 val;

	if (phy_intf_sel != PHY_INTF_SEL_GMII_MII &&
	    phy_intf_sel != PHY_INTF_SEL_RGMII &&
	    phy_intf_sel != PHY_INTF_SEL_RMII)
		return -EINVAL;

	val = readl(gmac->cfg + SF19A2890_GMAC_MISC);
	val &= ~SF19A2890_PHY_INTF_SEL;
	val |= FIELD_PREP(SF19A2890_PHY_INTF_SEL, phy_intf_sel);
	writel(val, gmac->cfg + SF19A2890_GMAC_MISC);

	return 0;
}

/*
 * The delay lines are calibrated per unit at the factory, in their own steps.
 * Returns 1 with the calibration in cal, 0 without a valid calibration or
 * without nvmem support, or an error.
 */
static int sf19a2890_gmac_get_cal(struct device *dev, u8 cal[2])
{
	struct nvmem_cell *cell;
	size_t len;
	void *buf;
	int ret;

	cell = devm_nvmem_cell_get(dev, "rgmii-delay");
	if (IS_ERR(cell)) {
		if (PTR_ERR(cell) == -ENOENT || PTR_ERR(cell) == -EOPNOTSUPP)
			return 0;
		return dev_err_probe(dev, PTR_ERR(cell),
				     "failed to get the delay calibration\n");
	}

	buf = nvmem_cell_read(cell, &len);
	if (IS_ERR(buf))
		return dev_err_probe(dev, PTR_ERR(buf),
				     "failed to read the delay calibration\n");

	/* An uncalibrated unit reads back erased flash */
	ret = -EINVAL;
	if (len == SF19A2890_DELAY_CAL_LEN)
		ret = hex2bin(cal, buf, 2);
	kfree(buf);
	if (ret) {
		dev_warn(dev, "no valid delay calibration, delay lines unchanged\n");
		return 0;
	}

	return 1;
}

/*
 * Without a calibration, leave the delay lines as they are. The RX delay line
 * is used only where phy-mode asks for an RX delay.
 */
static int sf19a2890_gmac_set_delays(struct device *dev,
				     struct sf19a2890_gmac *gmac,
				     struct plat_stmmacenet_data *plat_dat)
{
	phy_interface_t mode = plat_dat->phy_interface;
	bool rx_delay;
	u8 cal[2];
	int ret;

	if (!phy_interface_mode_is_rgmii(mode))
		return 0;

	ret = sf19a2890_gmac_get_cal(dev, cal);
	if (ret < 0)
		return ret;

	if (ret) {
		writel(cal[0], gmac->cfg + SF19A2890_GMAC_TX_DELAY);
		writel(cal[1], gmac->cfg + SF19A2890_GMAC_RX_DELAY);
	}

	/* With RX_DELAY_EN clear, the RX delay line is bypassed */
	rx_delay = mode == PHY_INTERFACE_MODE_RGMII_ID ||
		   mode == PHY_INTERFACE_MODE_RGMII_RXID;
	if (!rx_delay)
		writel(0, gmac->cfg + SF19A2890_GMAC_RX_DELAY_EN);
	else if (ret)
		writel(SF19A2890_RX_DELAY_EN,
		       gmac->cfg + SF19A2890_GMAC_RX_DELAY_EN);

	/*
	 * The TX delay line has no bypass, so stmmac must not ask the PHY for
	 * a TX delay, nor for an RX delay while the RX line is in use.
	 */
	plat_dat->has_internal_tx_delay = true;
	plat_dat->has_internal_rx_delay =
		readl(gmac->cfg + SF19A2890_GMAC_RX_DELAY_EN) &
		SF19A2890_RX_DELAY_EN;

	return 0;
}

static int sf19a2890_gmac_probe(struct platform_device *pdev)
{
	struct plat_stmmacenet_data *plat_dat;
	struct stmmac_resources stmmac_res;
	struct device *dev = &pdev->dev;
	struct sf19a2890_gmac *gmac;
	struct clk *clk;
	int ret;

	gmac = devm_kzalloc(dev, sizeof(*gmac), GFP_KERNEL);
	if (!gmac)
		return -ENOMEM;

	gmac->cfg = devm_platform_ioremap_resource(pdev, 1);
	if (IS_ERR(gmac->cfg))
		return dev_err_probe(dev, PTR_ERR(gmac->cfg),
				     "failed to map the configuration block\n");

	clk = devm_clk_get_enabled(dev, "byp_ref");
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk),
				     "failed to enable the byp_ref clock\n");

	ret = stmmac_get_platform_resources(pdev, &stmmac_res);
	if (ret)
		return ret;

	plat_dat = devm_stmmac_probe_config_dt(pdev, stmmac_res.mac);
	if (IS_ERR(plat_dat))
		return PTR_ERR(plat_dat);

	/* There is no snps,dwmac fallback, which would set these */
	plat_dat->core_type = DWMAC_CORE_GMAC;
	plat_dat->pmt = true;

	ret = sf19a2890_gmac_set_delays(dev, gmac, plat_dat);
	if (ret)
		return ret;

	plat_dat->bsp_priv = gmac;
	plat_dat->set_phy_intf_sel = sf19a2890_gmac_set_phy_intf_sel;

	return devm_stmmac_pltfr_probe(pdev, plat_dat, &stmmac_res);
}

static const struct of_device_id sf19a2890_gmac_match[] = {
	{ .compatible = "siflower,sf19a2890-gmac" },
	{ }
};
MODULE_DEVICE_TABLE(of, sf19a2890_gmac_match);

static struct platform_driver sf19a2890_gmac_driver = {
	.probe = sf19a2890_gmac_probe,
	.driver = {
		.name = "sf19a2890-gmac",
		.pm = &stmmac_pltfr_pm_ops,
		.of_match_table = sf19a2890_gmac_match,
	},
};
module_platform_driver(sf19a2890_gmac_driver);

MODULE_DESCRIPTION("Siflower SF19A2890 GMAC glue");
MODULE_LICENSE("GPL");
