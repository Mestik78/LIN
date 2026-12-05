#include <linux/module.h>
#include <linux/gpio.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/workqueue.h>
#include <linux/delay.h>

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("GPIODInterrupt with a 100 ms delay between LED toggles");

#define NR_GPIO_LEDS 3
#define GPIO_BUTTON 22
#define LED_DELAY_MS 100

static const int led_gpio[NR_GPIO_LEDS] = {25, 27, 4};
static struct gpio_desc *gpio_descriptors[NR_GPIO_LEDS];
static struct gpio_desc *desc_button;
static int gpio_button_irqn;
static unsigned int led_state = 0x7;
static struct work_struct toggle_work;

/* Process context: msleep() is allowed here, unlike in the interrupt handler */
static void toggle_leds(struct work_struct *work)
{
	int i;

	for (i = 0; i < NR_GPIO_LEDS; i++) {
		led_state ^= 1 << i;
		gpiod_set_value_cansleep(gpio_descriptors[i], (led_state >> i) & 1);
		if (i < NR_GPIO_LEDS - 1)
			msleep(LED_DELAY_MS);
	}
}

static irqreturn_t gpio_irq_handler(int irq, void *dev_id)
{
	static unsigned long last_interrupt;

	if (time_before(jiffies, last_interrupt + 20))
		return IRQ_HANDLED;
	last_interrupt = jiffies;

	schedule_work(&toggle_work);
	return IRQ_HANDLED;
}

static int __init gpioint_init(void)
{
	int i, err;

	for (i = 0; i < NR_GPIO_LEDS; i++) {
		err = gpio_request(led_gpio[i], "led_delay");
		if (err)
			goto err_leds;
		gpio_descriptors[i] = gpio_to_desc(led_gpio[i]);
		gpiod_direction_output(gpio_descriptors[i], (led_state >> i) & 1);
	}

	err = gpio_request(GPIO_BUTTON, "button_delay");
	if (err)
		goto err_leds;
	desc_button = gpio_to_desc(GPIO_BUTTON);
	gpiod_direction_input(desc_button);
	gpio_button_irqn = gpiod_to_irq(desc_button);

	INIT_WORK(&toggle_work, toggle_leds);

	err = request_irq(gpio_button_irqn, gpio_irq_handler, IRQF_TRIGGER_RISING,
			  "button_leds_delay", NULL);
	if (err)
		goto err_button;
	return 0;

err_button:
	gpio_free(GPIO_BUTTON);
err_leds:
	while (i--)
		gpio_free(led_gpio[i]);
	return err;
}

static void __exit gpioint_exit(void)
{
	int i;

	free_irq(gpio_button_irqn, NULL);
	cancel_work_sync(&toggle_work);
	for (i = 0; i < NR_GPIO_LEDS; i++) {
		gpiod_set_value(gpio_descriptors[i], 0);
		gpio_free(led_gpio[i]);
	}
	gpio_free(GPIO_BUTTON);
}

module_init(gpioint_init);
module_exit(gpioint_exit);
