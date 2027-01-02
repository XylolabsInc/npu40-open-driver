// SPDX-License-Identifier: GPL-2.0-only OR Apache-2.0
// Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc.

#include <linux/device.h>
#include <linux/hwmon.h>
#include <linux/kobject.h>
#include <linux/slab.h>
#include <linux/sysfs.h>

#include "npu40_drv.h"

/* Telemetry helpers (caller holds io_rwsem read lock and verified online) */

int npu40_read_power_rail(struct npu40_dev *dev, bool extra,
			  struct npu40_power_reading *out)
{
	u32 reg0, reg1;
	u16 mfg_id = 0;
	int ret;

	if (!npu40_fw_supports_power(dev->fw_ver))
		return -EOPNOTSUPP;

	if (extra) {
		reg0 = npu40_reg_read(dev, NPU40_REG_PWR_EXTRA_0);
		reg1 = npu40_reg_read(dev, NPU40_REG_PWR_EXTRA_1);
	} else {
		reg0 = npu40_reg_read(dev, NPU40_REG_PWR_TOTAL_0);
		reg1 = npu40_reg_read(dev, NPU40_REG_PWR_TOTAL_1);
	}

	if (reg0 == NPU40_MMIO_DEAD || reg1 == NPU40_MMIO_DEAD)
		return -ENODEV;

	ret = npu40_decode_power_sensor(reg0, reg1, out, &mfg_id);
	if (ret == -EOPNOTSUPP && mfg_id != 0U && !dev->unknown_pmic_logged) {
		dev->unknown_pmic_logged = true;
		dev_warn(&dev->pdev->dev,
			 "unsupported power sensor mfg_id=0x%04x\n", mfg_id);
	}
	return ret;
}

int npu40_read_temps(struct npu40_dev *dev, int *bus, int *ne,
		     int *mem, int *pcie, int *misc)
{
	int t_bus = 0, t_ne = 0, t_mem = 0, t_pcie = 0, t_misc = 0;

	if (npu40_fw_is_legacy(dev->fw_ver, dev->fw_patch)) {
		u32 mc = npu40_reg_read(dev, NPU40_REG_MON_CTRL);

		if (mc == NPU40_MMIO_DEAD)
			return -ENODEV;
		t_ne = (s8)(mc & 0xFFU);
		t_bus = (s8)((mc >> 8) & 0xFFU);
	} else {
		u32 ms = npu40_reg_read(dev, NPU40_REG_MON_STATUS);
		u32 ms2 = npu40_reg_read(dev, NPU40_REG_MON_STATUS2);

		if (ms == NPU40_MMIO_DEAD || ms2 == NPU40_MMIO_DEAD)
			return -ENODEV;
		t_mem = (s8)(ms & 0xFFU);
		t_pcie = (s8)((ms >> 8) & 0xFFU);
		t_ne = (s8)((ms >> 16) & 0xFFU);
		t_bus = (s8)((ms >> 24) & 0xFFU);
		t_misc = (s8)((ms2 >> 24) & 0xFFU);
	}

	if (bus)
		*bus = t_bus;
	if (ne)
		*ne = t_ne;
	if (mem)
		*mem = t_mem;
	if (pcie)
		*pcie = t_pcie;
	if (misc)
		*misc = t_misc;
	return 0;
}

int npu40_read_fan_duty(struct npu40_dev *dev, u32 *pct)
{
	u32 duty;

	if (npu40_fw_is_legacy(dev->fw_ver, dev->fw_patch)) {
		u32 mc = npu40_reg_read(dev, NPU40_REG_MON_CTRL);

		if (mc == NPU40_MMIO_DEAD)
			return -ENODEV;
		duty = (mc >> 16) & 0x7FU;
	} else {
		u32 ms2 = npu40_reg_read(dev, NPU40_REG_MON_STATUS2);

		if (ms2 == NPU40_MMIO_DEAD)
			return -ENODEV;
		if (!(ms2 & BIT(7)))
			duty = 0U;
		else
			duty = ms2 & 0x7FU;
	}

	if (duty > 100U)
		duty = 100U;
	*pct = duty;
	return 0;
}

int npu40_read_chip_id(struct npu40_dev *dev, u32 *chip_id)
{
	if (npu40_fw_is_legacy(dev->fw_ver, dev->fw_patch)) {
		*chip_id = 0U;
		return 0;
	}

	{
		u32 ms2 = npu40_reg_read(dev, NPU40_REG_MON_STATUS2);

		if (ms2 == NPU40_MMIO_DEAD)
			return -ENODEV;
		*chip_id = (ms2 >> 10) & 0x3U;
		return 0;
	}
}

int npu40_read_clk_npu(struct npu40_dev *dev, u32 *hz)
{
	u32 v = npu40_reg_read(dev, NPU40_REG_CLK_NPU);

	if (v == NPU40_MMIO_DEAD)
		return -ENODEV;
	*hz = v;
	return 0;
}

int npu40_read_clk_noc(struct npu40_dev *dev, u32 *hz)
{
	u32 v = npu40_reg_read(dev, NPU40_REG_CLK_NOC);

	if (v == NPU40_MMIO_DEAD)
		return -ENODEV;
	*hz = v;
	return 0;
}

int npu40_read_crc(struct npu40_dev *dev, u32 *crc)
{
	u32 v = npu40_reg_read(dev, NPU40_REG_FW_CRC);

	if (v == NPU40_MMIO_DEAD)
		return -ENODEV;
	*crc = v;
	return 0;
}

/* Non-blocking lock helper for sysfs and hwmon reads */
static bool npu40_sensor_trylock(struct npu40_dev *dev)
{
	if (!down_read_trylock(&dev->io_rwsem))
		return false;
	if (!READ_ONCE(dev->online)) {
		up_read(&dev->io_rwsem);
		return false;
	}
	return true;
}

static void npu40_sensor_unlock(struct npu40_dev *dev)
{
	up_read(&dev->io_rwsem);
}

/* hwmon interface */
#if IS_REACHABLE(CONFIG_HWMON)
static const char *const npu40_temp_labels[4] = {
	"bus", "npu_ne", "memory", "pcie"
};
static const char *const npu40_rail_labels[2] = {
	"total", "extra"
};

static umode_t npu40_hwmon_is_visible(const void *drvdata,
				      enum hwmon_sensor_types type,
				      u32 attr, int channel)
{
	(void)drvdata;

	switch (type) {
	case hwmon_temp:
		if (channel >= 0 && channel < 4 &&
		    (attr == hwmon_temp_input || attr == hwmon_temp_label))
			return 0444;
		return 0;

	case hwmon_power:
		if (channel >= 0 && channel < 2 &&
		    (attr == hwmon_power_input || attr == hwmon_power_label))
			return 0444;
		return 0;

	case hwmon_in:
		if (channel >= 0 && channel < 2 &&
		    (attr == hwmon_in_input || attr == hwmon_in_label))
			return 0444;
		return 0;

	case hwmon_curr:
		if (channel >= 0 && channel < 2 &&
		    (attr == hwmon_curr_input || attr == hwmon_curr_label))
			return 0444;
		return 0;

	case hwmon_pwm:
		if (channel == 0 && attr == hwmon_pwm_input)
			return 0444;
		return 0;

	default:
		return 0;
	}
}

static int npu40_hwmon_read_string(struct device *kdev,
				   enum hwmon_sensor_types type,
				   u32 attr, int channel, const char **str)
{
	(void)kdev;
	(void)attr;

	switch (type) {
	case hwmon_temp:
		if (channel < 0 || channel >= 4)
			return -EINVAL;
		*str = npu40_temp_labels[channel];
		return 0;

	case hwmon_power:
	case hwmon_in:
	case hwmon_curr:
		if (channel < 0 || channel >= 2)
			return -EINVAL;
		*str = npu40_rail_labels[channel];
		return 0;

	default:
		return -EOPNOTSUPP;
	}
}

static int npu40_hwmon_read(struct device *kdev, enum hwmon_sensor_types type,
			    u32 attr, int channel, long *val)
{
	struct npu40_dev *dev = dev_get_drvdata(kdev);
	int ret = -EOPNOTSUPP;

	if (!dev || !npu40_sensor_trylock(dev))
		return -ENODEV;

	switch (type) {
	case hwmon_temp:
		if (attr == hwmon_temp_input) {
			int t[4] = { 0, 0, 0, 0 };

			ret = npu40_read_temps(dev, &t[0], &t[1], &t[2], &t[3],
					       NULL);
			if (!ret && channel >= 0 && channel < 4)
				*val = (long)t[channel] * 1000L;
		}
		break;

	case hwmon_power:
		if (attr == hwmon_power_input && channel >= 0 && channel < 2) {
			struct npu40_power_reading r;

			ret = npu40_read_power_rail(dev, channel == 1, &r);
			if (!ret)
				*val = npu40_mw_to_uw_clamped(r.power_mw);
		}
		break;

	case hwmon_in:
		if (attr == hwmon_in_input && channel >= 0 && channel < 2) {
			struct npu40_power_reading r;

			ret = npu40_read_power_rail(dev, channel == 1, &r);
			if (!ret)
				*val = (long)r.voltage_mv;
		}
		break;

	case hwmon_curr:
		if (attr == hwmon_curr_input && channel >= 0 && channel < 2) {
			struct npu40_power_reading r;

			ret = npu40_read_power_rail(dev, channel == 1, &r);
			if (!ret)
				*val = (long)r.current_ma;
		}
		break;

	case hwmon_pwm:
		if (attr == hwmon_pwm_input && channel == 0) {
			u32 pct = 0;

			ret = npu40_read_fan_duty(dev, &pct);
			if (!ret)
				*val = (long)npu40_fan_pct_to_pwm(pct);
		}
		break;

	default:
		break;
	}

	npu40_sensor_unlock(dev);
	return ret;
}

static const struct hwmon_ops npu40_hwmon_ops = {
	.is_visible = npu40_hwmon_is_visible,
	.read = npu40_hwmon_read,
	.read_string = npu40_hwmon_read_string,
};

static const struct hwmon_channel_info *npu40_hwmon_info[] = {
	HWMON_CHANNEL_INFO(temp,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL),
	HWMON_CHANNEL_INFO(power,
			   HWMON_P_INPUT | HWMON_P_LABEL,
			   HWMON_P_INPUT | HWMON_P_LABEL),
	HWMON_CHANNEL_INFO(in,
			   HWMON_I_INPUT | HWMON_I_LABEL,
			   HWMON_I_INPUT | HWMON_I_LABEL),
	HWMON_CHANNEL_INFO(curr,
			   HWMON_C_INPUT | HWMON_C_LABEL,
			   HWMON_C_INPUT | HWMON_C_LABEL),
	HWMON_CHANNEL_INFO(pwm, HWMON_PWM_INPUT),
	NULL
};

static const struct hwmon_chip_info npu40_hwmon_chip_info = {
	.ops = &npu40_hwmon_ops,
	.info = npu40_hwmon_info,
};

int npu40_hwmon_init(struct npu40_dev *dev)
{
	struct device *hdev;

	hdev = hwmon_device_register_with_info(&dev->pdev->dev,
					       NPU40_DRIVER_NAME, dev,
					       &npu40_hwmon_chip_info, NULL);
	if (IS_ERR(hdev)) {
		dev->hwmon_dev = NULL;
		dev->hwmon_registered = false;
		return PTR_ERR(hdev);
	}

	dev->hwmon_dev = hdev;
	dev->hwmon_registered = true;
	return 0;
}

void npu40_hwmon_fini(struct npu40_dev *dev)
{
	if (dev->hwmon_dev) {
		hwmon_device_unregister(dev->hwmon_dev);
		dev->hwmon_dev = NULL;
	}
	dev->hwmon_registered = false;
}
#else
int npu40_hwmon_init(struct npu40_dev *dev)
{
	dev->hwmon_dev = NULL;
	dev->hwmon_registered = false;
	return 0;
}

void npu40_hwmon_fini(struct npu40_dev *dev)
{
	dev->hwmon_dev = NULL;
	dev->hwmon_registered = false;
}
#endif

/* Top-level class device sysfs attributes */
static ssize_t device_type_show(struct device *kdev,
				struct device_attribute *attr, char *buf)
{
	struct npu40_dev *dev = dev_get_drvdata(kdev);
	u8 val;

	(void)attr;
	if (!npu40_sensor_trylock(dev))
		return -ENODEV;
	val = dev->subsys.device_type;
	npu40_sensor_unlock(dev);
	return sysfs_emit(buf, "%u\n", val);
}
static DEVICE_ATTR_RO(device_type);

static ssize_t product_type_show(struct device *kdev,
				 struct device_attribute *attr, char *buf)
{
	struct npu40_dev *dev = dev_get_drvdata(kdev);
	u8 val;

	(void)attr;
	if (!npu40_sensor_trylock(dev))
		return -ENODEV;
	val = dev->subsys.product_type;
	npu40_sensor_unlock(dev);
	return sysfs_emit(buf, "%u\n", val);
}
static DEVICE_ATTR_RO(product_type);

static ssize_t board_type_show(struct device *kdev,
			       struct device_attribute *attr, char *buf)
{
	struct npu40_dev *dev = dev_get_drvdata(kdev);
	u8 val;

	(void)attr;
	if (!npu40_sensor_trylock(dev))
		return -ENODEV;
	val = dev->subsys.board_type;
	npu40_sensor_unlock(dev);
	return sysfs_emit(buf, "%u\n", val);
}
static DEVICE_ATTR_RO(board_type);

static ssize_t dram_capacity_show(struct device *kdev,
				  struct device_attribute *attr, char *buf)
{
	struct npu40_dev *dev = dev_get_drvdata(kdev);
	u32 gib;

	(void)attr;
	if (!npu40_sensor_trylock(dev))
		return -ENODEV;
	gib = dev->subsys.dram_banks * 4U;
	npu40_sensor_unlock(dev);
	return sysfs_emit(buf, "%u\n", gib);
}
static DEVICE_ATTR_RO(dram_capacity);

static ssize_t power_total_show(struct device *kdev,
				struct device_attribute *attr, char *buf)
{
	struct npu40_dev *dev = dev_get_drvdata(kdev);
	struct npu40_power_reading r;
	int ret;

	(void)attr;
	if (!npu40_sensor_trylock(dev))
		return -ENODEV;
	ret = npu40_read_power_rail(dev, false, &r);
	npu40_sensor_unlock(dev);
	if (ret)
		return ret;
	return sysfs_emit(buf, "%d\n", r.power_mw);
}
static DEVICE_ATTR_RO(power_total);

static ssize_t power_npu_show(struct device *kdev,
			      struct device_attribute *attr, char *buf)
{
	struct npu40_dev *dev = dev_get_drvdata(kdev);
	struct npu40_power_reading r;
	int ret;

	(void)attr;
	if (!npu40_sensor_trylock(dev))
		return -ENODEV;
	ret = npu40_read_power_rail(dev, true, &r);
	npu40_sensor_unlock(dev);
	if (ret)
		return ret;
	return sysfs_emit(buf, "%d\n", r.power_mw);
}
static DEVICE_ATTR_RO(power_npu);

static ssize_t clock_npu_show(struct device *kdev,
			      struct device_attribute *attr, char *buf)
{
	struct npu40_dev *dev = dev_get_drvdata(kdev);
	u32 hz = 0;
	int ret;

	(void)attr;
	if (!npu40_sensor_trylock(dev))
		return -ENODEV;
	ret = npu40_read_clk_npu(dev, &hz);
	npu40_sensor_unlock(dev);
	if (ret)
		return ret;
	return sysfs_emit(buf, "%u\n", hz);
}
static DEVICE_ATTR_RO(clock_npu);

static ssize_t clock_bus_show(struct device *kdev,
			      struct device_attribute *attr, char *buf)
{
	struct npu40_dev *dev = dev_get_drvdata(kdev);
	u32 hz = 0;
	int ret;

	(void)attr;
	if (!npu40_sensor_trylock(dev))
		return -ENODEV;
	ret = npu40_read_clk_noc(dev, &hz);
	npu40_sensor_unlock(dev);
	if (ret)
		return ret;
	return sysfs_emit(buf, "%u\n", hz);
}
static DEVICE_ATTR_RO(clock_bus);

static ssize_t temperature_show(struct device *kdev,
				struct device_attribute *attr, char *buf)
{
	struct npu40_dev *dev = dev_get_drvdata(kdev);
	int bus = 0;
	int ret;

	(void)attr;
	if (!npu40_sensor_trylock(dev))
		return -ENODEV;
	ret = npu40_read_temps(dev, &bus, NULL, NULL, NULL, NULL);
	npu40_sensor_unlock(dev);
	if (ret)
		return ret;
	return sysfs_emit(buf, "%d\n", bus);
}
static DEVICE_ATTR_RO(temperature);

static ssize_t version_show(struct device *kdev,
			    struct device_attribute *attr, char *buf)
{
	struct npu40_dev *dev = dev_get_drvdata(kdev);
	u32 maj, min, patch;

	(void)attr;
	if (!npu40_sensor_trylock(dev))
		return -ENODEV;
	maj = dev->fw_ver >> 16;
	min = dev->fw_ver & 0xFFFFU;
	patch = dev->fw_patch;
	npu40_sensor_unlock(dev);
	return sysfs_emit(buf, "%u.%u.%u\n", maj, min, patch);
}
static DEVICE_ATTR_RO(version);

static ssize_t crc_show(struct device *kdev,
			struct device_attribute *attr, char *buf)
{
	struct npu40_dev *dev = dev_get_drvdata(kdev);
	u32 crc = 0;
	int ret;

	(void)attr;
	if (!npu40_sensor_trylock(dev))
		return -ENODEV;
	ret = npu40_read_crc(dev, &crc);
	npu40_sensor_unlock(dev);
	if (ret)
		return ret;
	return sysfs_emit(buf, "0x%08x\n", crc);
}
static DEVICE_ATTR_RO(crc);

static ssize_t fast_abi_version_show(struct device *kdev,
				     struct device_attribute *attr, char *buf)
{
	(void)kdev;
	(void)attr;
	return sysfs_emit(buf, "%u\n", NPU40_FAST_ABI_VERSION);
}
static DEVICE_ATTR_RO(fast_abi_version);

static struct attribute *npu40_dev_attrs[] = {
	&dev_attr_device_type.attr,
	&dev_attr_product_type.attr,
	&dev_attr_board_type.attr,
	&dev_attr_dram_capacity.attr,
	&dev_attr_power_total.attr,
	&dev_attr_power_npu.attr,
	&dev_attr_clock_npu.attr,
	&dev_attr_clock_bus.attr,
	&dev_attr_temperature.attr,
	&dev_attr_version.attr,
	&dev_attr_crc.attr,
	&dev_attr_fast_abi_version.attr,
	NULL,
};
static const struct attribute_group npu40_dev_group = {
	.attrs = npu40_dev_attrs,
};

const struct attribute_group *npu40_dev_groups[] = {
	&npu40_dev_group,
	NULL,
};

/* Per-core nested sysfs kobjects: npus/cluster_<0..1>/core_<8,0..3>/{state,nr_infers} */
struct npu40_core_attr {
	struct attribute attr;
	ssize_t (*show)(struct npu40_core_kobj *ck, char *buf);
};

static ssize_t npu40_core_state_show(struct npu40_core_kobj *ck, char *buf)
{
	struct npu40_dev *dev = ck->dev;
	u32 st;

	if (!npu40_sensor_trylock(dev))
		return -ENODEV;
	st = READ_ONCE(dev->cores[ck->seq].state);
	npu40_sensor_unlock(dev);
	return sysfs_emit(buf, "%u\n", st);
}

static ssize_t npu40_core_nr_infers_show(struct npu40_core_kobj *ck, char *buf)
{
	struct npu40_dev *dev = ck->dev;
	s64 cnt;

	if (!npu40_sensor_trylock(dev))
		return -ENODEV;
	cnt = atomic64_read(&dev->cores[ck->seq].nr_infers);
	npu40_sensor_unlock(dev);
	return sysfs_emit(buf, "%lld\n", (long long)cnt);
}

static struct npu40_core_attr npu40_attr_core_state = {
	.attr = { .name = "state", .mode = 0444 },
	.show = npu40_core_state_show,
};

static struct npu40_core_attr npu40_attr_core_nr_infers = {
	.attr = { .name = "nr_infers", .mode = 0444 },
	.show = npu40_core_nr_infers_show,
};

static struct attribute *npu40_core_attrs[] = {
	&npu40_attr_core_state.attr,
	&npu40_attr_core_nr_infers.attr,
	NULL,
};
ATTRIBUTE_GROUPS(npu40_core);

static ssize_t npu40_core_sysfs_show(struct kobject *kobj,
				     struct attribute *attr, char *buf)
{
	struct npu40_core_kobj *ck = container_of(kobj, struct npu40_core_kobj, kobj);
	struct npu40_core_attr *ca = container_of(attr, struct npu40_core_attr, attr);

	return ca->show(ck, buf);
}

static const struct sysfs_ops npu40_core_sysfs_ops = {
	.show = npu40_core_sysfs_show,
};

static void npu40_core_kobj_release(struct kobject *kobj)
{
	struct npu40_core_kobj *ck = container_of(kobj, struct npu40_core_kobj, kobj);
	struct npu40_dev *dev = ck->dev;

	kfree(ck);
	if (dev)
		kref_put(&dev->kref, npu40_dev_release);
}

static struct kobj_type npu40_core_ktype = {
	.sysfs_ops = &npu40_core_sysfs_ops,
	.release = npu40_core_kobj_release,
	.default_groups = npu40_core_groups,
};

int npu40_sysfs_init(struct npu40_dev *dev)
{
	u32 cl, seq;
	int ret;

	dev->npus_kobj = kobject_create_and_add("npus", &dev->cdev_dev->kobj);
	if (!dev->npus_kobj)
		return -ENOMEM;

	for (cl = 0; cl < NPU40_NUM_CLUSTERS; cl++) {
		char name[16];

		snprintf(name, sizeof(name), "cluster_%u", cl);
		dev->cluster_kobj[cl] = kobject_create_and_add(name,
							       dev->npus_kobj);
		if (!dev->cluster_kobj[cl]) {
			ret = -ENOMEM;
			goto err_fini;
		}
	}

	for (seq = 0; seq < NPU40_NUM_CORES; seq++) {
		struct npu40_core_kobj *ck;
		u32 c_cl = 0, c_hw = 0;

		npu40_core_topology(seq, &c_cl, &c_hw);
		ck = kzalloc(sizeof(*ck), GFP_KERNEL);
		if (!ck) {
			ret = -ENOMEM;
			goto err_fini;
		}
		ck->dev = dev;
		ck->seq = seq;
		kref_get(&dev->kref);

		ret = kobject_init_and_add(&ck->kobj, &npu40_core_ktype,
					   dev->cluster_kobj[c_cl],
					   "core_%u", c_hw);
		if (ret) {
			kobject_put(&ck->kobj);
			goto err_fini;
		}
		dev->core_kobj[seq] = ck;
	}

	return 0;

err_fini:
	npu40_sysfs_fini(dev);
	return ret;
}

void npu40_sysfs_fini(struct npu40_dev *dev)
{
	u32 seq, cl;

	for (seq = 0; seq < NPU40_NUM_CORES; seq++) {
		if (dev->core_kobj[seq]) {
			kobject_put(&dev->core_kobj[seq]->kobj);
			dev->core_kobj[seq] = NULL;
		}
	}
	for (cl = 0; cl < NPU40_NUM_CLUSTERS; cl++) {
		if (dev->cluster_kobj[cl]) {
			kobject_put(dev->cluster_kobj[cl]);
			dev->cluster_kobj[cl] = NULL;
		}
	}
	if (dev->npus_kobj) {
		kobject_put(dev->npus_kobj);
		dev->npus_kobj = NULL;
	}
}
