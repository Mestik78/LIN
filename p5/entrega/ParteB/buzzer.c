#include <linux/module.h>
#include <asm-generic/errno.h>
#include <linux/init.h>
#include <linux/pwm.h>
#include <linux/gpio.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/timer.h>
#include <linux/workqueue.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>

MODULE_DESCRIPTION("Test-buzzer Kernel Module - FDI-UCM");
MODULE_AUTHOR("Juan Carlos Saez");
MODULE_LICENSE("GPL");

#define PWM_DEVICE_NAME "pwmchip0"
#define MAX_MELODY_SIZE PAGE_SIZE
#define MAX_WRITE_SIZE (4 * MAX_MELODY_SIZE) /* notas como texto ocupan hasta 14 bytes, pero 4 como music_step */
#define READ_BUFFER_SIZE 32
#define MIN_BEAT 20
#define MAX_BEAT 300
#define MANUAL_DEBOUNCE

#define GPIO_BUTTON 22
struct gpio_desc *desc_button = NULL;
static int gpio_button_irqn = -1;

struct pwm_device *pwm_device = NULL;
struct pwm_state pwm_state;

static struct timer_list my_timer;

/* Structure to represent a note or rest in a melodic line  */
struct music_step {
	unsigned int freq : 24; /* Frequency in centihertz */
	unsigned int len : 8; /* Duration of the note */
};

static struct music_step *melody;
static struct music_step *next_note;
static DEFINE_SPINLOCK(buzzer_lock);
static bool playing;
static unsigned long note_start_time;
static long note_remaining_time = -1;
static unsigned int beat = 120;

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

		if (kstrtouint(duration_text, 16,
			       &duration)) /* longitud invalida */
			return -EINVAL;

		if (duration > 0xff) /* duración mayor al límite */
			return -EINVAL;

		if (freq == 0 && duration == 0) /* early terminator */
			return -EINVAL;

		if (i ==
		    capacity -
			    1) /* elementos en string van a superar el máximo */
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
static inline int calculate_delay_ms(unsigned int note_len,
				     unsigned int qnote_ref)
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
static void play_next_note(struct work_struct *work)
{
	struct music_step note;
	unsigned long flags;

	spin_lock_irqsave(&buzzer_lock, flags);
	if (!playing) {
		spin_unlock_irqrestore(&buzzer_lock, flags);
		return;
	}
	if (note_remaining_time == 0) {
		note_remaining_time = -1;
		next_note++;
	}
	note = *next_note;

	if (is_end_marker(&note)) {
		next_note = NULL;
		playing = false;
		spin_unlock_irqrestore(&buzzer_lock, flags);
		pwm_disable(pwm_device);
		return;
	}
	if (next_note == melody)
		pwm_init_state(pwm_device, &pwm_state);
	spin_unlock_irqrestore(&buzzer_lock, flags);

	/* Obtain period from frequency */
	pwm_state.period = freq_to_period_ns(note.freq);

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
	}

	spin_lock_irqsave(&buzzer_lock, flags);
	if (playing) {
		unsigned long delay;

		if (note_remaining_time != -1) {
			delay = note_remaining_time;
			note_remaining_time = -1;
		} else {
			delay = msecs_to_jiffies(
				calculate_delay_ms(note.len, beat));
		}
		note_start_time = jiffies;
		mod_timer(&my_timer, note_start_time + delay);
	}
	spin_unlock_irqrestore(&buzzer_lock, flags);
}

static DECLARE_WORK(note_work, play_next_note);

static void fire_timer(struct timer_list *timer)
{
	unsigned long flags;

	spin_lock_irqsave(&buzzer_lock, flags);
	if (note_remaining_time == -1) {
		next_note++;
		if (playing)
			schedule_work(&note_work);
	}
	spin_unlock_irqrestore(&buzzer_lock, flags);
}

static void stop_playback(void)
{
	del_timer_sync(&my_timer);
	cancel_work_sync(&note_work);
	pwm_disable(pwm_device);
}

static void toggle_play_pause(struct work_struct *work)
{
	unsigned long flags;

	spin_lock_irqsave(&buzzer_lock, flags);
	if (playing) {
		playing = false;
		if (timer_pending(&my_timer)) {
			unsigned long elapsed = jiffies - note_start_time;
			unsigned long duration =
				my_timer.expires - note_start_time;

			note_remaining_time =
				elapsed < duration ? duration - elapsed : 0;
		}
		spin_unlock_irqrestore(&buzzer_lock, flags);
		stop_playback();
		return;
	}
	if (!next_note)
		next_note = melody;
	playing = true;
	schedule_work(&note_work);
	spin_unlock_irqrestore(&buzzer_lock, flags);
}

static DECLARE_WORK(button_work, toggle_play_pause);

/* Interrupt handler for button **/
static irqreturn_t gpio_irq_handler(int irq, void *dev_id)
{
#ifdef MANUAL_DEBOUNCE
	static unsigned long last_interrupt = 0;
	unsigned long diff = jiffies - last_interrupt;
	if (diff < 20)
		return IRQ_HANDLED;

	last_interrupt = jiffies;
#endif

	schedule_work(&button_work);
	return IRQ_HANDLED;
}

static ssize_t buzzer_read(struct file *file, char __user *buf, size_t len,
			   loff_t *off)
{
	char kbuf[READ_BUFFER_SIZE];
	size_t nr_bytes;
	unsigned int current_beat;
	unsigned long flags;

	if (!len || *off > 0)
		return 0;

	spin_lock_irqsave(&buzzer_lock, flags);
	current_beat = beat;
	spin_unlock_irqrestore(&buzzer_lock, flags);
	nr_bytes = sprintf(kbuf, "beat=%u\n", current_beat);
	if (len < nr_bytes)
		return -ENOSPC;
	if (copy_to_user(buf, kbuf, nr_bytes))
		return -EFAULT;

	*off += nr_bytes;
	return nr_bytes;
}

static int buzzer_play_music(char *text)
{
	struct music_step *new_melody;
	struct music_step *old_melody;
	unsigned long flags;
	int ret;

	if (!text || !*text)
		return -EINVAL;

	new_melody = vmalloc(MAX_MELODY_SIZE);
	if (!new_melody)
		return -ENOMEM;

	ret = parse_melody(text, new_melody,
			   MAX_MELODY_SIZE / sizeof(*new_melody));
	if (ret) {
		vfree(new_melody);
		return ret;
	}

	spin_lock_irqsave(&buzzer_lock, flags);
	if (playing) {
		spin_unlock_irqrestore(&buzzer_lock, flags);
		vfree(new_melody);
		return -EBUSY;
	}

	old_melody = melody;
	melody = new_melody;
	next_note = melody;
	note_remaining_time = -1;
	spin_unlock_irqrestore(&buzzer_lock, flags);

	vfree(old_melody);
	return 0;
}

static ssize_t buzzer_write(struct file *file, const char __user *buf,
			    size_t len, loff_t *off)
{
	char *kbuf;
	char *text;
	char *command;
	ssize_t ret;

	if (!len)
		return 0;
	if (len > MAX_WRITE_SIZE)
		return -ENOSPC;

	kbuf = vmalloc(len + 1);
	if (!kbuf)
		return -ENOMEM;

	if (copy_from_user(kbuf, buf, len)) {
		ret = -EFAULT;
		goto free_buffer;
	}
	kbuf[len] = '\0';
	if (strlen(kbuf) != len) {
		ret = -EINVAL;
		goto free_buffer;
	}

	text = kbuf;
	command = strsep(&text, " ");
	if (!strcmp(command, "music")) {
		ret = buzzer_play_music(text);
	} else if (!strcmp(command, "beat")) {
		unsigned int new_beat;

		if (!text || kstrtouint(text, 10, &new_beat) ||
		    new_beat < MIN_BEAT || new_beat > MAX_BEAT) {
			ret = -EINVAL;
		} else {
			unsigned long flags;

			spin_lock_irqsave(&buzzer_lock, flags);
			beat = new_beat;
			spin_unlock_irqrestore(&buzzer_lock, flags);
			ret = 0;
		}
	} else {
		ret = -EINVAL;
	}
	if (!ret)
		ret = len;

free_buffer:
	vfree(kbuf);
	return ret;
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
	unsigned long flags;
	int ret;

	/* Request utilization of PWM0 device */
	pwm_device = pwm_request(0, PWM_DEVICE_NAME);

	if (IS_ERR(pwm_device))
		return PTR_ERR(pwm_device);

	melody = vmalloc(MAX_MELODY_SIZE);
	if (!melody) {
		pwm_free(pwm_device);
		return -ENOMEM;
	}

	*melody = (struct music_step){ 0, 0 };

	/* Create timer */
	timer_setup(&my_timer, fire_timer, 0);

	/* Requesting Button's GPIO */
	if ((ret = gpio_request(GPIO_BUTTON, "button"))) {
		pr_err("ERROR: GPIO %d request\n", GPIO_BUTTON);
		goto free_melody;
	}

	/* Configure Button */
	if (!(desc_button = gpio_to_desc(GPIO_BUTTON))) {
		pr_err("GPIO %d is not valid\n", GPIO_BUTTON);
		ret = -EINVAL;
		goto free_button;
	}

	//configure the BUTTON GPIO as input
	ret = gpiod_direction_input(desc_button);
	if (ret)
		goto free_button;

	/*
  ** The lines below are commented because gpiod_set_debounce is not supported
  ** in the Raspberry pi. Debounce is handled manually in this driver.
  */
#ifndef MANUAL_DEBOUNCE
	//Debounce the button with a delay of 200ms
	if ((ret = gpiod_set_debounce(desc_button, 200)) < 0) {
		pr_err("ERROR: gpio_set_debounce - %d\n", GPIO_BUTTON);
		goto free_button;
	}
#endif

	//Get the IRQ number for our GPIO
	gpio_button_irqn = gpiod_to_irq(desc_button);
	if (gpio_button_irqn < 0) {
		ret = gpio_button_irqn;
		goto free_button;
	}
	pr_info("IRQ Number = %d\n", gpio_button_irqn);

	ret = request_irq(gpio_button_irqn, gpio_irq_handler,
			  IRQF_TRIGGER_RISING,
			  "button_buzzer", NULL);
	if (ret) {
		pr_err("my_device: cannot register IRQ ");
		goto free_button;
	}

	ret = misc_register(&buzzer_device);
	if (ret)
		goto free_button_irq;

	return 0;

free_button_irq:
	free_irq(gpio_button_irqn, NULL);
	cancel_work_sync(&button_work);
	spin_lock_irqsave(&buzzer_lock, flags);
	playing = false;
	spin_unlock_irqrestore(&buzzer_lock, flags);
	stop_playback();
free_button:
	gpio_free(GPIO_BUTTON);
free_melody:
	vfree(melody);
	pwm_free(pwm_device);
	return ret;
}

static void __exit pwm_module_exit(void)
{
	unsigned long flags;

	misc_deregister(&buzzer_device);
	free_irq(gpio_button_irqn, NULL);
	cancel_work_sync(&button_work);
	spin_lock_irqsave(&buzzer_lock, flags);
	playing = false;
	spin_unlock_irqrestore(&buzzer_lock, flags);
	stop_playback();
	gpio_free(GPIO_BUTTON);
	vfree(melody);

	/* Release PWM device */
	pwm_free(pwm_device);
}

module_init(pwm_module_init);
module_exit(pwm_module_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("PWM test");
