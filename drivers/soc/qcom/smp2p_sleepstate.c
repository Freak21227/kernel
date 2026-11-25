// SPDX-License-Identifier: GPL-2.0-only
/*
 * Tell a remote processor over SMP2P whether the system sleeps, and let it
 * wake the system.
 *
 * The audio DSP holds back what it has for the host (sensor events) while
 * the host sleeps, unless it may wake it: the host
 * keeps a "sleepstate" bit up while awake, and the DSP raises its own entry
 * ("sleepstate_see") to ask the host to wake before it sends.
 */

#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/soc/qcom/smem_state.h>
#include <linux/suspend.h>

#define SLEEPSTATE_AWAKE	BIT(0)
/* Stay up this long after the remote asked, for its messages to arrive */
#define SLEEPSTATE_WAKE_MS	200

struct smp2p_sleepstate {
	struct device *dev;
	struct qcom_smem_state *state;
	struct wakeup_source *ws;
	struct notifier_block pm_nb;
};

static int smp2p_sleepstate_pm_notify(struct notifier_block *nb,
				      unsigned long event, void *unused)
{
	struct smp2p_sleepstate *ss = container_of(nb, struct smp2p_sleepstate,
						   pm_nb);

	switch (event) {
	case PM_SUSPEND_PREPARE:
		qcom_smem_state_update_bits(ss->state, SLEEPSTATE_AWAKE, 0);
		break;
	case PM_POST_SUSPEND:
		qcom_smem_state_update_bits(ss->state, SLEEPSTATE_AWAKE,
					    SLEEPSTATE_AWAKE);
		break;
	}

	return NOTIFY_DONE;
}

static irqreturn_t smp2p_sleepstate_irq(int irq, void *data)
{
	struct smp2p_sleepstate *ss = data;

	dev_dbg(ss->dev, "remote asks the host to stay awake\n");
	pm_wakeup_ws_event(ss->ws, SLEEPSTATE_WAKE_MS, true);

	return IRQ_HANDLED;
}

static int smp2p_sleepstate_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct smp2p_sleepstate *ss;
	unsigned int bit;
	int irq, ret;

	ss = devm_kzalloc(dev, sizeof(*ss), GFP_KERNEL);
	if (!ss)
		return -ENOMEM;
	ss->dev = dev;

	ss->state = devm_qcom_smem_state_get(dev, NULL, &bit);
	if (IS_ERR(ss->state))
		return dev_err_probe(dev, PTR_ERR(ss->state),
				     "no sleepstate smem state\n");

	ss->ws = wakeup_source_register(dev, "smp2p-sleepstate");
	if (!ss->ws)
		return -ENOMEM;

	irq = platform_get_irq(pdev, 0);
	if (irq < 0) {
		ret = irq;
		goto unregister_ws;
	}

	ret = devm_request_threaded_irq(dev, irq, NULL, smp2p_sleepstate_irq,
					IRQF_ONESHOT, "smp2p-sleepstate", ss);
	if (ret) {
		dev_err(dev, "cannot request irq: %d\n", ret);
		goto unregister_ws;
	}

	ss->pm_nb.notifier_call = smp2p_sleepstate_pm_notify;
	ret = register_pm_notifier(&ss->pm_nb);
	if (ret)
		goto unregister_ws;

	qcom_smem_state_update_bits(ss->state, SLEEPSTATE_AWAKE,
				    SLEEPSTATE_AWAKE);
	platform_set_drvdata(pdev, ss);

	return 0;

unregister_ws:
	wakeup_source_unregister(ss->ws);
	return ret;
}

static void smp2p_sleepstate_remove(struct platform_device *pdev)
{
	struct smp2p_sleepstate *ss = platform_get_drvdata(pdev);

	unregister_pm_notifier(&ss->pm_nb);
	wakeup_source_unregister(ss->ws);
}

static const struct of_device_id smp2p_sleepstate_of_match[] = {
	{ .compatible = "qcom,smp2p-sleepstate" },
	{}
};
MODULE_DEVICE_TABLE(of, smp2p_sleepstate_of_match);

static struct platform_driver smp2p_sleepstate_driver = {
	.probe = smp2p_sleepstate_probe,
	.remove = smp2p_sleepstate_remove,
	.driver = {
		.name = "qcom_smp2p_sleepstate",
		.of_match_table = smp2p_sleepstate_of_match,
	},
};
module_platform_driver(smp2p_sleepstate_driver);

MODULE_DESCRIPTION("Qualcomm SMP2P sleep state");
MODULE_LICENSE("GPL");
