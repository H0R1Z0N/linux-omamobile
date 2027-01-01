// SPDX-License-Identifier: GPL-2.0-only
/*
 * Scale the shared Krait L2 cache clock (and the CX corner it needs) with the
 * fastest CPU. Raises happen at once, drops are delayed to avoid churn.
 */
#include <linux/clk.h>
#include <linux/cpufreq.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/workqueue.h>

struct l2_level {
	unsigned int cpu_khz;	/* used up to this CPU speed */
	unsigned long l2_hz;
	unsigned int corner;	/* rpmpd level: 3 SVS SoC, 4 nominal, 6 super turbo */
};

/* MSM8974 l2-fmax: 576 MHz at SVS SoC, 1036.8 MHz at nominal, 1728 MHz at super turbo */
static const struct l2_level levels[] = {
	{ 652800, 576000000, 3 },
	{ 1267200, 1036800000, 4 },
	{ UINT_MAX, 1728000000, 6 },
};

struct l2_scale {
	struct device *dev;
	struct clk *clk;
	struct mutex lock;	/* protects khz and cur */
	struct notifier_block nb;
	struct delayed_work drop;
	unsigned int khz[NR_CPUS];
	int cur;
};

static int l2_wanted(struct l2_scale *l2)
{
	unsigned int cpu, max = 0;
	int i = 0;

	for_each_possible_cpu(cpu)
		max = max(max, l2->khz[cpu]);
	while (max > levels[i].cpu_khz)
		i++;
	return i;
}

static int l2_set(struct l2_scale *l2, int new)
{
	const struct l2_level *l = &levels[new];
	int ret, old = l2->cur;

	if (new == old)
		return 0;
	if (new > old) {
		ret = dev_pm_genpd_set_performance_state(l2->dev, l->corner);
		if (ret)
			goto err;
	}
	ret = clk_set_rate(l2->clk, l->l2_hz);
	if (ret)
		goto err;	/* keeps the higher corner */
	if (new < old)
		dev_pm_genpd_set_performance_state(l2->dev, l->corner);
	l2->cur = new;
	return 0;
err:
	dev_err_ratelimited(l2->dev, "L2 to %lu Hz failed: %d\n", l->l2_hz, ret);
	return ret;
}

static void l2_drop(struct work_struct *work)
{
	struct l2_scale *l2 = container_of(work, struct l2_scale, drop.work);

	mutex_lock(&l2->lock);
	l2_set(l2, l2_wanted(l2));
	mutex_unlock(&l2->lock);
}

static int l2_notify(struct notifier_block *nb, unsigned long event, void *data)
{
	struct l2_scale *l2 = container_of(nb, struct l2_scale, nb);
	struct cpufreq_freqs *f = data;
	unsigned int cpu;
	int want;

	if (event != CPUFREQ_POSTCHANGE)
		return NOTIFY_OK;

	mutex_lock(&l2->lock);
	for_each_cpu(cpu, f->policy->related_cpus)
		l2->khz[cpu] = f->new;
	want = l2_wanted(l2);
	if (want > l2->cur)
		l2_set(l2, want);
	else if (want < l2->cur)
		schedule_delayed_work(&l2->drop, msecs_to_jiffies(50));
	mutex_unlock(&l2->lock);
	return NOTIFY_OK;
}

static int l2_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct l2_scale *l2;
	unsigned int cpu;
	int ret;

	l2 = devm_kzalloc(dev, sizeof(*l2), GFP_KERNEL);
	if (!l2)
		return -ENOMEM;
	l2->dev = dev;
	l2->clk = devm_clk_get(dev, NULL);
	if (IS_ERR(l2->clk))
		return dev_err_probe(dev, PTR_ERR(l2->clk), "no L2 clock\n");
	if (!dev->pm_domain)
		return dev_err_probe(dev, -ENODEV, "no power domain\n");
	mutex_init(&l2->lock);
	INIT_DELAYED_WORK(&l2->drop, l2_drop);
	platform_set_drvdata(pdev, l2);

	pm_runtime_enable(dev);
	ret = pm_runtime_resume_and_get(dev);
	if (ret)
		goto disable;

	/* Start at the middle level until the first CPU speed change */
	for_each_possible_cpu(cpu)
		l2->khz[cpu] = cpufreq_quick_get(cpu) ?: levels[1].cpu_khz;
	l2->cur = -1;
	ret = l2_set(l2, 1);
	if (ret)
		goto put;
	l2->nb.notifier_call = l2_notify;
	ret = cpufreq_register_notifier(&l2->nb, CPUFREQ_TRANSITION_NOTIFIER);
	if (ret)
		goto put;
	schedule_delayed_work(&l2->drop, msecs_to_jiffies(50));
	return 0;
put:
	pm_runtime_put_sync(dev);
disable:
	pm_runtime_disable(dev);
	return ret;
}

static void l2_remove(struct platform_device *pdev)
{
	struct l2_scale *l2 = platform_get_drvdata(pdev);

	cpufreq_unregister_notifier(&l2->nb, CPUFREQ_TRANSITION_NOTIFIER);
	cancel_delayed_work_sync(&l2->drop);
	/* Leave a speed that is safe at the lowest corner */
	mutex_lock(&l2->lock);
	l2_set(l2, 0);
	mutex_unlock(&l2->lock);
	pm_runtime_put_sync(l2->dev);
	pm_runtime_disable(l2->dev);
}

static const struct of_device_id l2_match[] = {
	{ .compatible = "qcom,msm8974-krait-l2-scale" },
	{}
};
MODULE_DEVICE_TABLE(of, l2_match);

static struct platform_driver l2_driver = {
	.probe = l2_probe,
	.remove = l2_remove,
	.driver = { .name = "krait-l2-scale", .of_match_table = l2_match },
};
module_platform_driver(l2_driver);

MODULE_DESCRIPTION("Krait L2 cache clock scaling");
MODULE_LICENSE("GPL");
