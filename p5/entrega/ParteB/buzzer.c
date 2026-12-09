#include <linux/module.h>
#include <asm-generic/errno.h>
#include <linux/init.h>
#include <linux/tty.h> /* For fg_console */
#include <linux/kd.h>  /* For KDSETLED */
#include <linux/vt_kern.h>
#include <linux/pwm.h>
#include <linux/workqueue.h>
#include <linux/delay.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>

MODULE_DESCRIPTION("Test-buzzer Kernel Module - FDI-UCM");
MODULE_AUTHOR("Juan Carlos Saez");
MODULE_LICENSE("GPL");

#define PWM_DEVICE_NAME "pwmchip0"

struct pwm_device *pwm_device = NULL;
struct pwm_state pwm_state;

/* Work descriptor */
struct work_struct my_work;

/* Structure to represent a note or rest in a melodic line  */
struct music_step
{
	unsigned int freq : 24; /* Frequency in centihertz */
	unsigned int len : 8;	/* Duration of the note */
};

static inline int parse_melody(char *text, struct music_step *steps,
			       size_t capacity)
{
	char *note;
	char *freq_text;
	char *duration_text;
	size_t i = 0;
	unsigned int freq;
	unsigned int duration;

	if (capacity == 0)
		return -ENOSPC;

	while ((note = strsep(&text, ",")) != NULL) {
		duration_text = note;
		freq_text = strsep(&duration_text, ":");

		if (!duration_text) /* falta el : */
			return -EINVAL;

		if (kstrtouint(freq_text, 10, &freq)) /* frecuencia invalida */
			return -EINVAL;

		if (freq > 0xffffff) /* frecuencia mayor al límite */
			return -EINVAL;

		if (kstrtouint(duration_text, 16, &duration)) /* longitud invalida */
			return -EINVAL;

		if (duration > 0xff) /* duración mayor al límite */
			return -EINVAL;

		if (freq == 0 && duration == 0) /* early terminator */
			return -EINVAL;

		if (i == capacity - 1) /* elementos en string van a superar el máximo */
			return -ENOSPC;

		steps[i].freq = freq;
		steps[i].len = duration;
		i++;
	}

	steps[i].freq = 0;
	steps[i].len = 0;
	return 0;
}

/* Transform frequency in centiHZ into period in nanoseconds */
static inline unsigned int freq_to_period_ns(unsigned int frequency)
{
	if (frequency == 0)
		return 0;
	else
		return DIV_ROUND_CLOSEST_ULL(100000000000UL, frequency);
}

/* Check if the current step is and end marker */
static inline int is_end_marker(struct music_step *step)
{
	return (step->freq == 0 && step->len == 0);
}

/**
 *  Transform note length into ms,
 * taking the beat of a quarter note as reference
 */
static inline int calculate_delay_ms(unsigned int note_len, unsigned int qnote_ref)
{
	unsigned char duration = (note_len & 0x7f);
	unsigned char triplet = (note_len & 0x80);
	unsigned char i = 0;
	unsigned char current_duration;
	int total = 0;

	/* Calculate the total duration of the note
	 * as the summation of the figures that make
	 * up this note (bits 0-6)
	 */
	while (duration) {
		current_duration = (duration) & (1 << i);

		if (current_duration) {
			/* Scale note accordingly */
			if (triplet)
				current_duration = (current_duration * 3) / 2;
			/*
			 * 24000/qnote_ref denote number of ms associated
			 * with a whole note (redonda)
			 */
			total += (240000) / (qnote_ref * current_duration);
			/* Clear bit */
			duration &= ~(1 << i);
		}
		i++;
	}
	return total;
}


/* Work's handler function */
static void my_wq_function(struct work_struct *work)
{
	char melody_text[] = "19600:0x10,29366:0x10,29366:0x10,29366:0x10,31113:0x10,29366:0x10,26163:0x10,29366:0x10,29366:0x10,29366:0x10,23308:0x10,29366:0x10,19600:0x10,29366:0x10,29366:0x10,29366:0x10,31113:0x10,29366:0x10,26163:0x10,29366:0x10,29366:0x10,29366:0x10,23308:0x10,29366:0x10,19600:0x10,29366:0x10,29366:0x10,29366:0x10,31113:0x10,29366:0x10,26163:0x10,29366:0x10,29366:0x10,29366:0x10,23308:0x10,29366:0x10,26163:0x10,29366:0x10,22000:0x10,29366:0x10,23308:0x10,29366:0x10,26163:0x10,29366:0x10,22000:0x10,29366:0x10,23308:0x10,29366:0x10,19600:0x10,29366:0x10,29366:0x10,29366:0x10,31113:0x10,29366:0x10,26163:0x10,29366:0x10,29366:0x10,29366:0x10,23308:0x10,29366:0x10,19600:0x10,29366:0x10,29366:0x10,29366:0x10,31113:0x10,29366:0x10,26163:0x10,29366:0x10,29366:0x10,29366:0x10,23308:0x10,29366:0x10,19600:0x10,29366:0x10,29366:0x10,29366:0x10,31113:0x10,29366:0x10,26163:0x10,29366:0x10,29366:0x10,29366:0x10,23308:0x10,29366:0x10,26163:0x10,29366:0x10,22000:0x10,29366:0x10,23308:0x10,29366:0x10,19600:0x10,29366:0x10,17461:0x10,29366:0x10,15556:0x10,29366:0x10,14683:0x10,29366:0x10,29366:0x10,29366:0x10,31113:0x10,29366:0x10,26163:0x10,29366:0x10,29366:0x10,29366:0x10,22000:0x10,29366:0x10,14683:0x10,29366:0x10,29366:0x10,29366:0x10,31113:0x10,29366:0x10,26163:0x10,29366:0x10,29366:0x10,29366:0x10,22000:0x10,29366:0x10,14683:0x10,29366:0x10,22000:0x10,29366:0x10,26163:0x10,29366:0x10,29366:0x10,29366:0x10,31113:0x10,29366:0x10,34923:0x10,29366:0x10,29366:0x10,29366:0x10,31113:0x10,29366:0x10,26163:0x10,29366:0x10,29366:0x10,29366:0x10,23308:0x10,29366:0x10,22000:0x10,29366:0x10,14683:0x10,29366:0x10,29366:0x10,29366:0x10,31113:0x10,29366:0x10,26163:0x10,29366:0x10,29366:0x10,29366:0x10,22000:0x10,29366:0x10,14683:0x10,29366:0x10,29366:0x10,29366:0x10,31113:0x10,29366:0x10,26163:0x10,29366:0x10,29366:0x10,29366:0x10,22000:0x10,29366:0x10,14683:0x10,29366:0x10,26163:0x10,29366:0x10,29366:0x10,29366:0x10,31113:0x10,29366:0x10,34923:0x10,29366:0x10,29366:0x10,29366:0x10,31113:0x10,29366:0x10,26163:0x10,29366:0x10,29366:0x10,29366:0x10,23308:0x10,29366:0x10,26163:0x10,29366:0x10,22000:0x10,29366:0x10,19600:0x2";
	struct music_step melodic_line[10];
	const int beat = 120; /* 120 quarter notes per minute */
	struct music_step *next;

	if (parse_melody(melody_text, melodic_line, ARRAY_SIZE(melodic_line)))
		return;

	pwm_init_state(pwm_device, &pwm_state);

	/* Play notes sequentially until end marker is found */
	for (next = melodic_line; !is_end_marker(next); next++) {
		/* Obtain period from frequency */
		pwm_state.period = freq_to_period_ns(next->freq);

		/**
		 * Disable temporarily to allow repeating the same consecutive
		 * notes in the melodic line
		 **/
		pwm_disable(pwm_device);

		/* If period==0, its a rest (silent note) */
		if (pwm_state.period > 0) {
			/* Set duty cycle to 70 to maintain the same timbre */
			pwm_set_relative_duty_cycle(&pwm_state, 70, 100);
			pwm_state.enabled = true;
			/* Apply state */
			pwm_apply_state(pwm_device, &pwm_state);
		} else {
			/* Disable for rest */
			pwm_disable(pwm_device);
		}

		/* Wait for duration of the note or reset */
		msleep(calculate_delay_ms(next->len, beat));
	}

	pwm_disable(pwm_device);
}

static ssize_t buzzer_read(struct file *file, char __user *buf, size_t len,
			   loff_t *off)
{
	pr_info("buzzer: read requested %zu bytes\n", len);
	return 0;
}

static ssize_t buzzer_write(struct file *file, const char __user *buf,
			    size_t len, loff_t *off)
{
	pr_info("buzzer: write received %zu bytes\n", len);
	return len;
}

static const struct file_operations buzzer_fops = {
	.owner = THIS_MODULE,
	.read = buzzer_read,
	.write = buzzer_write,
};

static struct miscdevice buzzer_device = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "buzzer",
	.fops = &buzzer_fops,
	.mode = 0666,
};

static int __init pwm_module_init(void)
{
	int ret;

	/* Request utilization of PWM0 device */
	pwm_device = pwm_request(0, PWM_DEVICE_NAME);

	if (IS_ERR(pwm_device))
		return PTR_ERR(pwm_device);

	/* Initialize work structure (with function) */
	INIT_WORK(&my_work, my_wq_function);

	ret = misc_register(&buzzer_device);
	if (ret) {
		pwm_free(pwm_device);
		return ret;
	}

	/* Enqueue work */
	schedule_work(&my_work);

	return 0;
}

static void __exit pwm_module_exit(void)
{
	misc_deregister(&buzzer_device);

	/* Wait until defferred work has finished */
	flush_work(&my_work);

	/* Release PWM device */
	pwm_free(pwm_device);
}

module_init(pwm_module_init);
module_exit(pwm_module_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("PWM test");
