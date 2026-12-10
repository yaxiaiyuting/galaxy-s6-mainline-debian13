// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung Galaxy S6 (SM-G9209 / Exynos 7420) Fingerprint Companion Driver
 *
 * Exposes /dev/vfsspi for REE-side power, reset, DRDY interrupt notification,
 * and SPI4 clock gating/frequency control while TrustZone (t-base-302A FP
 * Trustlet / Secure Driver) owns the TZPC-protected SPI4 controller
 * (0x14D70000) and pinctrl_ese (0x14CA0000).
 *
 * NEVER accesses SPI4 MMIO or pinctrl_ese registers from REE.
 */

#include <linux/arm-smccc.h>
#include <linux/atomic.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/gpio/driver.h>
#include <linux/gpio/machine.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/pid.h>
#include <linux/pinctrl/pinconf-generic.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/rcupdate.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <dt-bindings/clock/exynos7-clk.h>

#include "vfs7xxx_uapi.h"

#define DRV_NAME "vfs7xxx-pwr"

/* Exynos 7420 TrustZone SMCs for fingerprint OCP (gpv7-4) and PM */
#define MC_FC_FP_PM_SUSPEND		0x83000021
#define MC_FC_FP_PM_RESUME		0x83000022
#define MC_FC_FP_BTP_OCP_HIGH		0x83000023
#define MC_FC_FP_BTP_OCP_LOW		0x83000024
#define MC_FC_FP_BTP_OCP_NONE		0x83000025
#define MC_FC_FP_PM_SUSPEND_RETAIN	0x83000026

#define SLOW_BAUD_RATE			4800000U
#define MAX_BAUD_RATE			19200000U
#define BAUD_RATE_COEF			1000U

static bool standalone = true;
module_param(standalone, bool, 0444);
MODULE_PARM_DESC(standalone, "Register standalone G9209 device if no DT node is present (default: true)");

struct vfsspi_pwr_data {
	struct device *dev;
	struct miscdevice misc;
	struct mutex lock;
	spinlock_t irq_lock;
	spinlock_t sig_lock;

	/* GPIOs (acquired via DT or standalone gpiochip lookup) */
	bool standalone_gpios;
	struct gpio_device *gdev_drdy;
	struct gpio_device *gdev_ldo1;
	struct gpio_device *gdev_ldo2;
	struct gpio_device *gdev_sleep;
	struct gpio_desc *drdy_gpio;	/* gpa0-7, input, rising EINT, pull-down */
	struct gpio_desc *ldo1_gpio;	/* gpf1-6, output */
	struct gpio_desc *ldo2_gpio;	/* gpf1-7, output */
	struct gpio_desc *sleep_gpio;	/* gpf3-4, output (RST/SLEEP) */

	/* SPI4 clocks (CMU_PERIC1 + CMU_TOP0, safe REE CCF) */
	bool standalone_clks;
	struct clk *pclk_spi4;		/* clock_peric1: PCLK_SPI4 */
	struct clk *sclk_spi4_user;	/* clock_peric1: SCLK_SPI4 */
	struct clk *sclk_spi4_top;	/* clock_top0: CLK_SCLK_SPI4 */

	int drdy_irq;
	atomic_t irq_enabled;
	atomic_t drdy_events;
	wait_queue_head_t drdy_wq;

	struct pid *user_pid;
	int signal_id;

	bool is_opened;
	bool ldo_onoff;
	bool clk_enabled;
	unsigned int current_spi_speed;
	unsigned int orient;
	unsigned int sensortype;
	bool lockscreen_mode;
	unsigned long irq_count;
};

static struct vfsspi_pwr_data *g_vfsspi;
static struct platform_device *g_standalone_pdev;

static inline long vfsspi_tz_smc(u32 cmd)
{
	struct arm_smccc_res res;

	arm_smccc_smc(cmd, 0, 0, 0, 0, 0, 0, 0, &res);
	return (long)res.a0;
}

static void vfsspi_send_drdy_signal(struct vfsspi_pwr_data *v)
{
	struct pid *pid;
	struct task_struct *task;
	unsigned long flags;
	int sig;

	atomic_inc(&v->drdy_events);
	wake_up_interruptible(&v->drdy_wq);

	spin_lock_irqsave(&v->sig_lock, flags);
	pid = get_pid(v->user_pid);
	sig = v->signal_id;
	spin_unlock_irqrestore(&v->sig_lock, flags);

	if (pid && sig > 0) {
		rcu_read_lock();
		task = pid_task(pid, PIDTYPE_PID);
		if (task) {
			int ret = send_sig_info(sig, SEND_SIG_PRIV, task);

			if (ret < 0)
				dev_err_ratelimited(v->dev, "send_sig_info(%d) failed: %d\n",
						    sig, ret);
		}
		rcu_read_unlock();
	}

	if (pid)
		put_pid(pid);
}

static irqreturn_t vfsspi_drdy_irq(int irq, void *dev_id)
{
	struct vfsspi_pwr_data *v = dev_id;
	unsigned long flags;
	bool fire = false;

	/* Filter edge-replay when IRQ is re-enabled while DRDY is low */
	if (gpiod_get_value(v->drdy_gpio) != 1)
		return IRQ_HANDLED;

	spin_lock_irqsave(&v->irq_lock, flags);
	if (atomic_read(&v->irq_enabled)) {
		disable_irq_nosync(v->drdy_irq);
		atomic_set(&v->irq_enabled, 0);
		v->irq_count++;
		fire = true;
	}
	spin_unlock_irqrestore(&v->irq_lock, flags);

	if (fire)
		vfsspi_send_drdy_signal(v);

	return IRQ_HANDLED;
}

static void vfsspi_enable_irq(struct vfsspi_pwr_data *v)
{
	unsigned long flags;

	spin_lock_irqsave(&v->irq_lock, flags);
	if (!atomic_read(&v->irq_enabled)) {
		atomic_set(&v->irq_enabled, 1);
		enable_irq(v->drdy_irq);
	}
	spin_unlock_irqrestore(&v->irq_lock, flags);
}

static void vfsspi_disable_irq(struct vfsspi_pwr_data *v)
{
	unsigned long flags;

	spin_lock_irqsave(&v->irq_lock, flags);
	if (atomic_read(&v->irq_enabled)) {
		disable_irq_nosync(v->drdy_irq);
		atomic_set(&v->irq_enabled, 0);
	}
	spin_unlock_irqrestore(&v->irq_lock, flags);
}

static void vfsspi_regulator_onoff(struct vfsspi_pwr_data *v, bool on)
{
	long smc_ret;

	if (on) {
		if (v->ldo_onoff)
			return;
		smc_ret = vfsspi_tz_smc(MC_FC_FP_BTP_OCP_HIGH);
		dev_info(v->dev, "power ON: OCP_HIGH smc=%ld\n", smc_ret);
		usleep_range(2950, 3050);
		gpiod_set_value(v->ldo2_gpio, 1);
		gpiod_set_value(v->ldo1_gpio, 1);
		v->ldo_onoff = true;
	} else {
		if (!v->ldo_onoff)
			return;
		gpiod_set_value(v->ldo1_gpio, 0);
		gpiod_set_value(v->ldo2_gpio, 0);
		smc_ret = vfsspi_tz_smc(MC_FC_FP_BTP_OCP_LOW);
		dev_info(v->dev, "power OFF: OCP_LOW smc=%ld\n", smc_ret);
		gpiod_set_value(v->sleep_gpio, 0);
		v->ldo_onoff = false;
	}
}

static void vfsspi_hard_reset(struct vfsspi_pwr_data *v)
{
	gpiod_set_value(v->sleep_gpio, 0);
	mdelay(1);
	gpiod_set_value(v->sleep_gpio, 1);
	mdelay(5);
}

static int vfsspi_enable_spi_clk(struct vfsspi_pwr_data *v, unsigned int speed_hz)
{
	struct clk *mux;
	unsigned long target_rate = (unsigned long)speed_hz * 2UL;
	int ret;

	if (!v->clk_enabled) {
		/* Ensure mout_sclk_spi4_user selects sclk_spi4 (not fin_pll) */
		if (v->sclk_spi4_top) {
			mux = clk_get_parent(v->sclk_spi4_user);
			if (!IS_ERR_OR_NULL(mux)) {
				ret = clk_set_parent(mux, v->sclk_spi4_top);
				if (ret)
					dev_warn(v->dev, "clk_set_parent(mout_sclk_spi4_user, sclk_spi4) failed: %d\n", ret);
			}
		}

		ret = clk_prepare_enable(v->pclk_spi4);
		if (ret) {
			dev_err(v->dev, "failed to enable pclk_spi4: %d\n", ret);
			return ret;
		}
		ret = clk_prepare_enable(v->sclk_spi4_user);
		if (ret) {
			dev_err(v->dev, "failed to enable sclk_spi4_user: %d\n", ret);
			clk_disable_unprepare(v->pclk_spi4);
			return ret;
		}
		v->clk_enabled = true;
	}

	ret = clk_set_rate(v->sclk_spi4_user, target_rate);
	if (ret)
		dev_warn(v->dev, "clk_set_rate(sclk_spi4_user, %lu) failed: %d\n",
			 target_rate, ret);

	dev_info(v->dev, "SPI4 clk ON: req=%u Hz (2x=%lu Hz) actual=%lu Hz pclk=%lu Hz\n",
		 speed_hz, target_rate, clk_get_rate(v->sclk_spi4_user),
		 clk_get_rate(v->pclk_spi4));
	return 0;
}

static void vfsspi_disable_spi_clk(struct vfsspi_pwr_data *v)
{
	if (!v->clk_enabled)
		return;

	clk_disable_unprepare(v->sclk_spi4_user);
	clk_disable_unprepare(v->pclk_spi4);
	v->clk_enabled = false;
	dev_info(v->dev, "SPI4 clk OFF\n");
}

static int vfsspi_ioctl_set_clk(struct vfsspi_pwr_data *v, unsigned long arg)
{
	u16 clock_khz = 0;

	if (copy_from_user(&clock_khz, (void __user *)arg, sizeof(clock_khz)))
		return -EFAULT;

	switch (clock_khz) {
	case 0:
		v->current_spi_speed = MAX_BAUD_RATE;
		break;
	case 0xFFFF:
		v->current_spi_speed = SLOW_BAUD_RATE;
		break;
	default:
		v->current_spi_speed = (unsigned int)clock_khz * BAUD_RATE_COEF;
		if (v->current_spi_speed > MAX_BAUD_RATE)
			v->current_spi_speed = MAX_BAUD_RATE;
		break;
	}

	return vfsspi_enable_spi_clk(v, v->current_spi_speed);
}

static int vfsspi_ioctl_register_signal(struct vfsspi_pwr_data *v, unsigned long arg)
{
	struct vfsspi_ioctl_register_signal req;
	struct pid *new_pid, *old_pid;
	unsigned long flags;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;

	new_pid = find_get_pid(req.user_pid);
	if (!new_pid) {
		dev_err(v->dev, "register_signal: pid %d not found\n", req.user_pid);
		return -ENODEV;
	}

	spin_lock_irqsave(&v->sig_lock, flags);
	old_pid = v->user_pid;
	v->user_pid = new_pid;
	v->signal_id = req.signal_id;
	spin_unlock_irqrestore(&v->sig_lock, flags);

	if (old_pid)
		put_pid(old_pid);

	dev_info(v->dev, "registered DRDY signal %d for pid %d\n",
		 req.signal_id, req.user_pid);
	return 0;
}

static int vfsspi_ioctl_set_drdy_int(struct vfsspi_pwr_data *v, unsigned long arg)
{
	u16 enable = 0;

	if (copy_from_user(&enable, (void __user *)arg, sizeof(enable)))
		return -EFAULT;

	if (!enable) {
		vfsspi_disable_irq(v);
		return 0;
	}

	atomic_set(&v->drdy_events, 0);
	vfsspi_enable_irq(v);

	/*
	 * Match vendor workaround: if DRDY was already asserted before enabling
	 * the rising-edge IRQ, deliver the notification immediately.
	 */
	if (gpiod_get_value(v->drdy_gpio) == 1) {
		dev_dbg(v->dev, "DRDY already high on enable; firing immediately\n");
		vfsspi_disable_irq(v);
		vfsspi_send_drdy_signal(v);
	}
	return 0;
}

static long vfsspi_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct vfsspi_pwr_data *v = filp->private_data;
	u32 val = 0;
	int ret = 0;

	if (_IOC_TYPE(cmd) != VFSSPI_IOCTL_MAGIC)
		return -ENOTTY;

	mutex_lock(&v->lock);
	switch (cmd) {
	case VFSSPI_IOCTL_DEVICE_RESET:
		vfsspi_hard_reset(v);
		break;

	case VFSSPI_IOCTL_DEVICE_SUSPEND:
		gpiod_set_value(v->sleep_gpio, 0);
		break;

	case VFSSPI_IOCTL_SET_CLK:
		ret = vfsspi_ioctl_set_clk(v, arg);
		break;

	case VFSSPI_IOCTL_DISABLE_SPI_CLOCK:
		vfsspi_disable_spi_clk(v);
		break;

	case VFSSPI_IOCTL_REGISTER_DRDY_SIGNAL:
		ret = vfsspi_ioctl_register_signal(v, arg);
		break;

	case VFSSPI_IOCTL_SET_DRDY_INT:
		ret = vfsspi_ioctl_set_drdy_int(v, arg);
		break;

	case VFSSPI_IOCTL_POWER_ON:
		vfsspi_regulator_onoff(v, true);
		break;

	case VFSSPI_IOCTL_POWER_OFF:
		vfsspi_regulator_onoff(v, false);
		break;

	case VFSSPI_IOCTL_POWER_CONTROL:
		if (copy_from_user(&val, (void __user *)arg, sizeof(val))) {
			ret = -EFAULT;
			break;
		}
		vfsspi_regulator_onoff(v, val != 0);
		break;

	case VFSSPI_IOCTL_SET_SPI_CONFIGURATION:
	case VFSSPI_IOCTL_RESET_SPI_CONFIGURATION:
	case VFSSPI_IOCTL_CPU_SPEEDUP:
		/* No-op on mainline REE (SPI4 pins owned by TZ; cpufreq handles boost) */
		break;

	case VFSSPI_IOCTL_SET_SENSOR_TYPE:
		if (copy_from_user(&val, (void __user *)arg, sizeof(val))) {
			ret = -EFAULT;
			break;
		}
		v->sensortype = val;
		break;

	case VFSSPI_IOCTL_SET_LOCKSCREEN:
		if (copy_from_user(&val, (void __user *)arg, sizeof(val))) {
			ret = -EFAULT;
			break;
		}
		v->lockscreen_mode = (val != 0);
		break;

	case VFSSPI_IOCTL_GET_SENSOR_ORIENT:
	case VFSSPI_IOCTL_GET_SENSOR_ORIENT_V18:
		if (copy_to_user((void __user *)arg, &v->orient, sizeof(v->orient)))
			ret = -EFAULT;
		break;

	default:
		dev_warn(v->dev, "unknown ioctl cmd=0x%08x\n", cmd);
		ret = -ENOTTY;
		break;
	}
	mutex_unlock(&v->lock);

	return ret;
}

static __poll_t vfsspi_poll(struct file *filp, poll_table *wait)
{
	struct vfsspi_pwr_data *v = filp->private_data;

	poll_wait(filp, &v->drdy_wq, wait);
	if (atomic_read(&v->drdy_events) > 0 || gpiod_get_value(v->drdy_gpio) == 1)
		return EPOLLIN | EPOLLRDNORM;
	return 0;
}

static ssize_t vfsspi_read(struct file *filp, char __user *buf, size_t count, loff_t *ppos)
{
	/* Secure TZ mode: SPI transfers happen inside TrustZone, REE read/write are no-ops */
	return 0;
}

static ssize_t vfsspi_write(struct file *filp, const char __user *buf, size_t count, loff_t *ppos)
{
	return 0;
}

static int vfsspi_open(struct inode *inode, struct file *filp)
{
	struct vfsspi_pwr_data *v = container_of(filp->private_data,
						 struct vfsspi_pwr_data, misc);

	mutex_lock(&v->lock);
	if (v->is_opened) {
		mutex_unlock(&v->lock);
		return -EBUSY;
	}

	if (!v->ldo_onoff) {
		vfsspi_regulator_onoff(v, true);
		msleep(100);
	}

	v->is_opened = true;
	atomic_set(&v->drdy_events, 0);
	filp->private_data = v;
	mutex_unlock(&v->lock);

	return nonseekable_open(inode, filp);
}

static int vfsspi_release(struct inode *inode, struct file *filp)
{
	struct vfsspi_pwr_data *v = filp->private_data;
	struct pid *old_pid;
	unsigned long flags;

	mutex_lock(&v->lock);
	vfsspi_disable_irq(v);
	vfsspi_disable_spi_clk(v);

	spin_lock_irqsave(&v->sig_lock, flags);
	old_pid = v->user_pid;
	v->user_pid = NULL;
	v->signal_id = 0;
	spin_unlock_irqrestore(&v->sig_lock, flags);
	if (old_pid)
		put_pid(old_pid);

	if (v->ldo_onoff)
		vfsspi_regulator_onoff(v, false);

	v->is_opened = false;
	mutex_unlock(&v->lock);
	return 0;
}

static const struct file_operations vfsspi_fops = {
	.owner		= THIS_MODULE,
	.open		= vfsspi_open,
	.release	= vfsspi_release,
	.read		= vfsspi_read,
	.write		= vfsspi_write,
	.poll		= vfsspi_poll,
	.unlocked_ioctl	= vfsspi_ioctl,
	.compat_ioctl	= compat_ptr_ioctl,
};

static ssize_t status_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct vfsspi_pwr_data *v = g_vfsspi;

	if (!v)
		return -ENODEV;

	return sysfs_emit(buf,
			  "opened=%d ldo=%d ldo1=%d ldo2=%d sleep=%d drdy=%d irq=%d irq_en=%d irq_cnt=%lu clk_en=%d sclk=%lu pclk=%lu orient=%u type=%u\n",
			  v->is_opened, v->ldo_onoff,
			  gpiod_get_value(v->ldo1_gpio),
			  gpiod_get_value(v->ldo2_gpio),
			  gpiod_get_value(v->sleep_gpio),
			  gpiod_get_value(v->drdy_gpio),
			  v->drdy_irq, atomic_read(&v->irq_enabled), v->irq_count,
			  v->clk_enabled,
			  clk_get_rate(v->sclk_spi4_user),
			  clk_get_rate(v->pclk_spi4),
			  v->orient, v->sensortype);
}
static DEVICE_ATTR_RO(status);

static struct attribute *vfsspi_attrs[] = {
	&dev_attr_status.attr,
	NULL,
};
ATTRIBUTE_GROUPS(vfsspi);

static struct gpio_desc *vfsspi_req_bank_gpio(const char *bank_label,
					      unsigned int offset,
					      const char *label,
					      enum gpiod_flags dflags,
					      struct gpio_device **out_gdev)
{
	struct gpio_device *gdev;
	struct gpio_chip *gc;
	struct gpio_desc *desc;

	gdev = gpio_device_find_by_label(bank_label);
	if (!gdev)
		return ERR_PTR(-EPROBE_DEFER);

	gc = gpio_device_get_chip(gdev);
	if (!gc) {
		gpio_device_put(gdev);
		return ERR_PTR(-ENODEV);
	}

	desc = gpiochip_request_own_desc(gc, offset, label, GPIO_ACTIVE_HIGH, dflags);
	if (IS_ERR(desc)) {
		gpio_device_put(gdev);
		return desc;
	}

	*out_gdev = gdev;
	return desc;
}

static struct clk *vfsspi_get_of_clk(const char *compat, u32 clk_id)
{
	struct device_node *np;
	struct of_phandle_args clkspec;
	struct clk *clk;

	np = of_find_compatible_node(NULL, NULL, compat);
	if (!np)
		return ERR_PTR(-ENODEV);

	clkspec.np = np;
	clkspec.args_count = 1;
	clkspec.args[0] = clk_id;

	clk = of_clk_get_from_provider(&clkspec);
	of_node_put(np);
	return clk;
}

static int vfsspi_acquire_resources(struct vfsspi_pwr_data *v)
{
	struct device *dev = v->dev;
	int ret;

	if (dev->of_node) {
		v->drdy_gpio = devm_gpiod_get(dev, "drdy", GPIOD_IN);
		if (IS_ERR(v->drdy_gpio))
			return dev_err_probe(dev, PTR_ERR(v->drdy_gpio), "drdy gpio\n");

		v->ldo1_gpio = devm_gpiod_get(dev, "ldo1", GPIOD_OUT_LOW);
		if (IS_ERR(v->ldo1_gpio))
			return dev_err_probe(dev, PTR_ERR(v->ldo1_gpio), "ldo1 gpio\n");

		v->ldo2_gpio = devm_gpiod_get(dev, "ldo2", GPIOD_OUT_LOW);
		if (IS_ERR(v->ldo2_gpio))
			return dev_err_probe(dev, PTR_ERR(v->ldo2_gpio), "ldo2 gpio\n");

		v->sleep_gpio = devm_gpiod_get(dev, "sleep", GPIOD_OUT_LOW);
		if (IS_ERR(v->sleep_gpio))
			return dev_err_probe(dev, PTR_ERR(v->sleep_gpio), "sleep gpio\n");

		v->pclk_spi4 = devm_clk_get(dev, "pclk");
		if (IS_ERR(v->pclk_spi4))
			return dev_err_probe(dev, PTR_ERR(v->pclk_spi4), "pclk\n");

		v->sclk_spi4_user = devm_clk_get(dev, "sclk");
		if (IS_ERR(v->sclk_spi4_user))
			return dev_err_probe(dev, PTR_ERR(v->sclk_spi4_user), "sclk\n");

		v->sclk_spi4_top = devm_clk_get_optional(dev, "sclk_top");
		if (IS_ERR(v->sclk_spi4_top))
			return dev_err_probe(dev, PTR_ERR(v->sclk_spi4_top), "sclk_top\n");

		of_property_read_u32(dev->of_node, "vfsspi-orient", &v->orient);
	} else {
		/* Standalone G9209 hardware map (verified in Phase 0) */
		v->standalone_gpios = true;
		v->drdy_gpio = vfsspi_req_bank_gpio("gpa0", 7, "vfsspi_drdy",
						    GPIOD_IN, &v->gdev_drdy);
		if (IS_ERR(v->drdy_gpio))
			return PTR_ERR(v->drdy_gpio);

		v->ldo1_gpio = vfsspi_req_bank_gpio("gpf1", 6, "vfsspi_ldo1",
						    GPIOD_OUT_LOW, &v->gdev_ldo1);
		if (IS_ERR(v->ldo1_gpio)) {
			ret = PTR_ERR(v->ldo1_gpio);
			goto err_drdy;
		}

		v->ldo2_gpio = vfsspi_req_bank_gpio("gpf1", 7, "vfsspi_ldo2",
						    GPIOD_OUT_LOW, &v->gdev_ldo2);
		if (IS_ERR(v->ldo2_gpio)) {
			ret = PTR_ERR(v->ldo2_gpio);
			goto err_ldo1;
		}

		v->sleep_gpio = vfsspi_req_bank_gpio("gpf3", 4, "vfsspi_sleep",
						     GPIOD_OUT_LOW, &v->gdev_sleep);
		if (IS_ERR(v->sleep_gpio)) {
			ret = PTR_ERR(v->sleep_gpio);
			goto err_ldo2;
		}

		v->standalone_clks = true;
		v->pclk_spi4 = vfsspi_get_of_clk("samsung,exynos7-clock-peric1", PCLK_SPI4);
		if (IS_ERR(v->pclk_spi4)) {
			ret = PTR_ERR(v->pclk_spi4);
			goto err_sleep;
		}

		v->sclk_spi4_user = vfsspi_get_of_clk("samsung,exynos7-clock-peric1", SCLK_SPI4);
		if (IS_ERR(v->sclk_spi4_user)) {
			ret = PTR_ERR(v->sclk_spi4_user);
			goto err_pclk;
		}

		v->sclk_spi4_top = vfsspi_get_of_clk("samsung,exynos7-clock-top0", CLK_SCLK_SPI4);
		if (IS_ERR(v->sclk_spi4_top)) {
			dev_warn(dev, "CLK_SCLK_SPI4 lookup failed (%ld), continuing\n",
				 PTR_ERR(v->sclk_spi4_top));
			v->sclk_spi4_top = NULL;
		}
	}

	/* Configure pull-down on DRDY (active-high) and no pull on outputs (stock DTS) */
	ret = gpiod_set_config(v->drdy_gpio,
			       pinconf_to_config_packed(PIN_CONFIG_BIAS_PULL_DOWN, 1));
	if (ret)
		dev_warn(dev, "drdy pull-down config returned %d\n", ret);

	gpiod_set_config(v->ldo1_gpio, pinconf_to_config_packed(PIN_CONFIG_BIAS_DISABLE, 0));
	gpiod_set_config(v->ldo2_gpio, pinconf_to_config_packed(PIN_CONFIG_BIAS_DISABLE, 0));
	gpiod_set_config(v->sleep_gpio, pinconf_to_config_packed(PIN_CONFIG_BIAS_DISABLE, 0));

	return 0;

err_pclk:
	clk_put(v->pclk_spi4);
err_sleep:
	gpiochip_free_own_desc(v->sleep_gpio);
	gpio_device_put(v->gdev_sleep);
err_ldo2:
	gpiochip_free_own_desc(v->ldo2_gpio);
	gpio_device_put(v->gdev_ldo2);
err_ldo1:
	gpiochip_free_own_desc(v->ldo1_gpio);
	gpio_device_put(v->gdev_ldo1);
err_drdy:
	gpiochip_free_own_desc(v->drdy_gpio);
	gpio_device_put(v->gdev_drdy);
	return ret;
}

static void vfsspi_release_resources(struct vfsspi_pwr_data *v)
{
	if (v->standalone_clks) {
		if (v->sclk_spi4_top)
			clk_put(v->sclk_spi4_top);
		clk_put(v->sclk_spi4_user);
		clk_put(v->pclk_spi4);
	}
	if (v->standalone_gpios) {
		gpiochip_free_own_desc(v->sleep_gpio);
		gpio_device_put(v->gdev_sleep);
		gpiochip_free_own_desc(v->ldo2_gpio);
		gpio_device_put(v->gdev_ldo2);
		gpiochip_free_own_desc(v->ldo1_gpio);
		gpio_device_put(v->gdev_ldo1);
		gpiochip_free_own_desc(v->drdy_gpio);
		gpio_device_put(v->gdev_drdy);
	}
}

static int vfsspi_pwr_probe(struct platform_device *pdev)
{
	struct vfsspi_pwr_data *v;
	int ret;

	v = devm_kzalloc(&pdev->dev, sizeof(*v), GFP_KERNEL);
	if (!v)
		return -ENOMEM;

	v->dev = &pdev->dev;
	mutex_init(&v->lock);
	spin_lock_init(&v->irq_lock);
	spin_lock_init(&v->sig_lock);
	init_waitqueue_head(&v->drdy_wq);
	atomic_set(&v->irq_enabled, 0);
	v->current_spi_speed = SLOW_BAUD_RATE;

	ret = vfsspi_acquire_resources(v);
	if (ret)
		return ret;

	v->drdy_irq = gpiod_to_irq(v->drdy_gpio);
	if (v->drdy_irq < 0) {
		dev_err(&pdev->dev, "gpiod_to_irq(drdy) failed: %d\n", v->drdy_irq);
		ret = v->drdy_irq;
		goto err_res;
	}

	ret = request_irq(v->drdy_irq, vfsspi_drdy_irq,
			  IRQF_TRIGGER_RISING | IRQF_NO_AUTOEN,
			  "vfsspi_irq", v);
	if (ret) {
		dev_err(&pdev->dev, "request_irq(%d) failed: %d\n", v->drdy_irq, ret);
		goto err_res;
	}

	v->misc.minor = MISC_DYNAMIC_MINOR;
	v->misc.name = "vfsspi";
	v->misc.fops = &vfsspi_fops;
	v->misc.mode = 0660;
	v->misc.parent = &pdev->dev;
	v->misc.groups = vfsspi_groups;

	ret = misc_register(&v->misc);
	if (ret) {
		dev_err(&pdev->dev, "misc_register(vfsspi) failed: %d\n", ret);
		goto err_irq;
	}

	platform_set_drvdata(pdev, v);
	g_vfsspi = v;

	dev_info(&pdev->dev, "registered /dev/vfsspi (drdy_irq=%d, pclk=%lu Hz, sclk=%lu Hz)\n",
		 v->drdy_irq, clk_get_rate(v->pclk_spi4), clk_get_rate(v->sclk_spi4_user));
	return 0;

err_irq:
	free_irq(v->drdy_irq, v);
err_res:
	vfsspi_release_resources(v);
	return ret;
}

static void vfsspi_pwr_remove(struct platform_device *pdev)
{
	struct vfsspi_pwr_data *v = platform_get_drvdata(pdev);

	g_vfsspi = NULL;
	misc_deregister(&v->misc);

	mutex_lock(&v->lock);
	vfsspi_disable_irq(v);
	vfsspi_disable_spi_clk(v);
	if (v->ldo_onoff)
		vfsspi_regulator_onoff(v, false);
	if (v->user_pid) {
		put_pid(v->user_pid);
		v->user_pid = NULL;
	}
	mutex_unlock(&v->lock);

	free_irq(v->drdy_irq, v);
	vfsspi_release_resources(v);
	dev_info(&pdev->dev, "removed /dev/vfsspi\n");
}

static int vfsspi_pwr_suspend(struct device *dev)
{
	struct vfsspi_pwr_data *v = dev_get_drvdata(dev);
	long smc_ret;

	mutex_lock(&v->lock);
	vfsspi_disable_spi_clk(v);
	if (v->ldo_onoff)
		vfsspi_regulator_onoff(v, false);
	smc_ret = vfsspi_tz_smc(MC_FC_FP_PM_SUSPEND);
	dev_info(dev, "suspend: PM_SUSPEND smc=%ld\n", smc_ret);
	mutex_unlock(&v->lock);
	return 0;
}

static int vfsspi_pwr_resume(struct device *dev)
{
	struct vfsspi_pwr_data *v = dev_get_drvdata(dev);
	long smc_ret;

	mutex_lock(&v->lock);
	smc_ret = vfsspi_tz_smc(MC_FC_FP_PM_RESUME);
	dev_info(dev, "resume: PM_RESUME smc=%ld\n", smc_ret);
	if (v->is_opened && !v->ldo_onoff)
		vfsspi_regulator_onoff(v, true);
	mutex_unlock(&v->lock);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(vfsspi_pwr_pm_ops, vfsspi_pwr_suspend, vfsspi_pwr_resume);

static const struct of_device_id vfsspi_pwr_of_match[] = {
	{ .compatible = "samsung,exynos7420-vfsspi-pwr" },
	{ }
};
MODULE_DEVICE_TABLE(of, vfsspi_pwr_of_match);

static struct platform_driver vfsspi_pwr_driver = {
	.driver = {
		.name = DRV_NAME,
		.of_match_table = vfsspi_pwr_of_match,
		.pm = pm_sleep_ptr(&vfsspi_pwr_pm_ops),
	},
	.probe = vfsspi_pwr_probe,
	.remove = vfsspi_pwr_remove,
};

static int __init vfsspi_pwr_init(void)
{
	int ret;

	ret = platform_driver_register(&vfsspi_pwr_driver);
	if (ret)
		return ret;

	if (standalone && !g_vfsspi) {
		g_standalone_pdev = platform_device_register_simple(DRV_NAME, -1, NULL, 0);
		if (IS_ERR(g_standalone_pdev)) {
			ret = PTR_ERR(g_standalone_pdev);
			g_standalone_pdev = NULL;
			platform_driver_unregister(&vfsspi_pwr_driver);
			return ret;
		}
		if (!g_vfsspi) {
			platform_device_unregister(g_standalone_pdev);
			g_standalone_pdev = NULL;
			platform_driver_unregister(&vfsspi_pwr_driver);
			return -ENODEV;
		}
	}

	return 0;
}

static void __exit vfsspi_pwr_exit(void)
{
	if (g_standalone_pdev) {
		platform_device_unregister(g_standalone_pdev);
		g_standalone_pdev = NULL;
	}
	platform_driver_unregister(&vfsspi_pwr_driver);
}

module_init(vfsspi_pwr_init);
module_exit(vfsspi_pwr_exit);

MODULE_AUTHOR("G9209 Mainline Port");
MODULE_DESCRIPTION("Samsung Exynos7420 VFS7xxx Fingerprint Power/Clock/DRDY Driver (/dev/vfsspi)");
MODULE_LICENSE("GPL");
