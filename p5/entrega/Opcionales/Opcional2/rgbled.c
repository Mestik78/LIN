#include <linux/module.h>
#include <linux/gpio.h>
#include <linux/kthread.h>
#include <linux/delay.h>
#include <linux/err.h>

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("rgbled: color sequence on LED RGB D4 using software PWM");

/* GPIOs wired with dupont cables to the R, G, B inputs of D4 (pins B26, B21, B20) */
static const int rgb_gpio[3] = {26, 21, 20};
static struct gpio_desc *rgb_desc[3];
static struct task_struct *thread;

#define PWM_STEPS  10
#define SLOT_US    200	/* one PWM period = PWM_STEPS * SLOT_US = 2 ms */
#define HOLD_MS    1000

/* Duty cycle (%) of R, G, B for each color of the sequence */
static const unsigned char colors[][3] = {
	{100, 0, 0},	/* red */
	{100, 50, 0},	/* orange */
	{100, 100, 0},	/* yellow */
	{0, 100, 0},	/* green */
	{0, 100, 100},	/* cyan */
	{0, 0, 100},	/* blue */
	{60, 0, 100},	/* purple */
	{100, 100, 100},/* white */
};

static int rgb_thread(void *data)
{
	unsigned long end;
	int c = 0, s, i;

	while (!kthread_should_stop()) {
		end = jiffies + msecs_to_jiffies(HOLD_MS);
		while (time_before(jiffies, end) && !kthread_should_stop()) {
			/* One software PWM period: pin is high while step < duty */
			for (s = 0; s < PWM_STEPS; s++) {
				for (i = 0; i < 3; i++)
					gpiod_set_value_cansleep(rgb_desc[i],
						s < colors[c][i] * PWM_STEPS / 100);
				usleep_range(SLOT_US, SLOT_US + 50);
			}
		}
		c = (c + 1) % ARRAY_SIZE(colors);
	}
	for (i = 0; i < 3; i++)
		gpiod_set_value_cansleep(rgb_desc[i], 0);
	return 0;
}

static int __init rgbled_init(void)
{
	int i, err;

	for (i = 0; i < 3; i++) {
		err = gpio_request(rgb_gpio[i], "rgbled");
		if (err)
			goto err_gpio;
		rgb_desc[i] = gpio_to_desc(rgb_gpio[i]);
		gpiod_direction_output(rgb_desc[i], 0);
	}

	thread = kthread_run(rgb_thread, NULL, "rgbled");
	if (IS_ERR(thread)) {
		err = PTR_ERR(thread);
		goto err_gpio;
	}
	return 0;

err_gpio:
	while (i--)
		gpio_free(rgb_gpio[i]);
	return err;
}

static void __exit rgbled_exit(void)
{
	int i;

	kthread_stop(thread);
	for (i = 0; i < 3; i++)
		gpio_free(rgb_gpio[i]);
}

module_init(rgbled_init);
module_exit(rgbled_exit);
