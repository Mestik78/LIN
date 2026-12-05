#include <linux/module.h>
#include <linux/gpio.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/timer.h>
#include <linux/spinlock.h>

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("timerleds: binary LED counter driven by a kernel timer, SW1 pauses/resumes");

#define NR_LEDS 3
#define GPIO_BUTTON 22

static const int led_gpio[NR_LEDS] = {25, 27, 4};
static struct gpio_desc *led_desc[NR_LEDS];
static struct gpio_desc *button_desc;
static int button_irq;

static unsigned int timer_period_ms = 500;
module_param(timer_period_ms, uint, 0444);
MODULE_PARM_DESC(timer_period_ms, "Period of the LED sequence in ms");

static struct timer_list timer;
static DEFINE_SPINLOCK(lock); /* protects running and counter */
static bool running = true;
static unsigned int counter;

static void set_leds(unsigned int mask)
{
	int i;

	for (i = 0; i < NR_LEDS; i++)
		gpiod_set_value(led_desc[i], (mask >> i) & 1);
}

static void timer_fn(struct timer_list *t)
{
	unsigned long flags;

	spin_lock_irqsave(&lock, flags);
	/* When paused the timer is simply not re-armed */
	if (running) {
		set_leds(counter++ & 0x7);
		mod_timer(t, jiffies + msecs_to_jiffies(timer_period_ms));
	}
	spin_unlock_irqrestore(&lock, flags);
}

static irqreturn_t button_handler(int irq, void *dev_id)
{
	static unsigned long last;
	unsigned long flags;

	if (time_before(jiffies, last + msecs_to_jiffies(100)))
		return IRQ_HANDLED;
	last = jiffies;

	/* del_timer_sync() cannot be used here: pausing only clears the flag */
	spin_lock_irqsave(&lock, flags);
	running = !running;
	if (running)
		mod_timer(&timer, jiffies + msecs_to_jiffies(timer_period_ms));
	spin_unlock_irqrestore(&lock, flags);
	return IRQ_HANDLED;
}

static int __init timerleds_init(void)
{
	int i, err;

	if (!timer_period_ms)
		return -EINVAL;

	for (i = 0; i < NR_LEDS; i++) {
		err = gpio_request(led_gpio[i], "timerleds_led");
		if (err)
			goto err_leds;
		led_desc[i] = gpio_to_desc(led_gpio[i]);
		gpiod_direction_output(led_desc[i], 0);
	}

	err = gpio_request(GPIO_BUTTON, "timerleds_button");
	if (err)
		goto err_leds;
	button_desc = gpio_to_desc(GPIO_BUTTON);
	gpiod_direction_input(button_desc);
	button_irq = gpiod_to_irq(button_desc);

	timer_setup(&timer, timer_fn, 0);

	err = request_irq(button_irq, button_handler, IRQF_TRIGGER_RISING,
			  "timerleds_button", NULL);
	if (err)
		goto err_button;

	mod_timer(&timer, jiffies + msecs_to_jiffies(timer_period_ms));
	return 0;

err_button:
	gpio_free(GPIO_BUTTON);
err_leds:
	while (i--)
		gpio_free(led_gpio[i]);
	return err;
}

static void __exit timerleds_exit(void)
{
	unsigned long flags;
	int i;

	free_irq(button_irq, NULL);

	spin_lock_irqsave(&lock, flags);
	running = false; /* the timer function will not re-arm itself */
	spin_unlock_irqrestore(&lock, flags);
	del_timer_sync(&timer);

	set_leds(0);
	for (i = 0; i < NR_LEDS; i++)
		gpio_free(led_gpio[i]);
	gpio_free(GPIO_BUTTON);
}

module_init(timerleds_init);
module_exit(timerleds_exit);
