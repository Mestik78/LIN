#include <linux/module.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/gpio.h>
#include <linux/interrupt.h>
#include <linux/pwm.h>
#include <linux/workqueue.h>
#include <linux/timer.h>
#include <linux/spinlock.h>

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("buzzer: melody player on /dev/buzzer, SW1 start/pause/resume");

#define GPIO_BUTTON 22
#define BUZZER_MAX_INPUT 8192
#define MAX_BEAT    1000

/* BEGIN PURE (also compiled by test/run.sh in user space) */
struct music_step {
	unsigned int freq : 24; /* Frequency in centihertz */
	unsigned int len : 8;	/* Duration of the note */
};

#define MAX_STEPS (PAGE_SIZE / sizeof(struct music_step))

static inline unsigned int freq_to_period_ns(unsigned int frequency)
{
	if (frequency == 0)
		return 0;
	return DIV_ROUND_CLOSEST_ULL(100000000000UL, frequency);
}

static inline int is_end_marker(struct music_step *step)
{
	return step->freq == 0 && step->len == 0;
}

static inline int calculate_delay_ms(unsigned int note_len, unsigned int qnote_ref)
{
	unsigned char duration = note_len & 0x7f;
	unsigned char triplet = note_len & 0x80;
	unsigned char i = 0;
	unsigned char current_duration;
	int total = 0;

	while (duration) {
		current_duration = duration & (1 << i);
		if (current_duration) {
			if (triplet)
				current_duration = (current_duration * 3) / 2;
			total += 240000 / (qnote_ref * current_duration);
			duration &= ~(1 << i);
		}
		i++;
	}
	return total;
}

/* Parses "freq:len,freq:len,..." into out (terminated by an end marker) */
static int parse_melody(char *s, struct music_step *out)
{
	unsigned int n = 0, freq, len;
	char *tok, *colon;

	while ((tok = strsep(&s, ",")) != NULL) {
		colon = strchr(tok, ':');
		if (!colon)
			return -EINVAL;
		*colon++ = '\0';
		if (kstrtouint(strim(tok), 0, &freq) || kstrtouint(strim(colon), 0, &len) ||
		    freq > 0xFFFFFF || len > 0xFF || n >= MAX_STEPS - 1)
			return -EINVAL;
		out[n].freq = freq;
		out[n].len = len;
		n++;
	}
	out[n].freq = 0;
	out[n].len = 0;
	return 0;
}
/* END PURE */

/* Notes in centihertz */
#define C4 26163
#define E4 32963
#define G4 39200
#define C5 52325

static const struct music_step default_melody[] = {
	{C4, 4}, {E4, 4}, {G4, 4}, {C5, 4}, {0, 2},
	{C5, 4}, {G4, 4}, {E4, 4}, {C4, 4}, {0, 0}
};

typedef enum { BUZZER_STOPPED, BUZZER_PAUSED, BUZZER_PLAYING } buzzer_state_t;
typedef enum { REQUEST_START, REQUEST_RESUME, REQUEST_PAUSE, REQUEST_NONE } buzzer_request_t;

static DEFINE_SPINLOCK(lock); /* protects state, request, next_note, beat and melody */
static buzzer_state_t buzzer_state = BUZZER_STOPPED;	/* only changed by the work */
static buzzer_request_t buzzer_request = REQUEST_NONE;	/* set by IRQ handler */
static struct music_step *melody;
static struct music_step *next_note;
static unsigned int beat = 120;

static struct pwm_device *pwm_device;
static struct pwm_state pwm_state;
static struct work_struct work;
static struct timer_list timer;
static int button_irq;

/* Deferred task: applies the pending request and plays one note */
static void play_step(struct work_struct *w)
{
	struct music_step note = {0, 0};
	unsigned long flags;
	unsigned int ms = 0;
	bool play = false;

	spin_lock_irqsave(&lock, flags);
	switch (buzzer_request) {
	case REQUEST_START:
		next_note = melody;
		buzzer_state = BUZZER_PLAYING;
		break;
	case REQUEST_RESUME:
		buzzer_state = BUZZER_PLAYING;
		break;
	case REQUEST_PAUSE:
		buzzer_state = BUZZER_PAUSED;
		if (next_note > melody)
			next_note--; /* resume from the interrupted note */
		break;
	default:
		break;
	}
	buzzer_request = REQUEST_NONE;

	if (buzzer_state == BUZZER_PLAYING) {
		if (is_end_marker(next_note)) {
			buzzer_state = BUZZER_STOPPED;
		} else {
			note = *next_note++;
			ms = calculate_delay_ms(note.len, beat);
			play = true;
		}
	}
	spin_unlock_irqrestore(&lock, flags);

	/* Disable first so that equal consecutive notes are distinguishable */
	pwm_disable(pwm_device);
	if (!play)
		return;

	if (note.freq) {
		pwm_state.period = freq_to_period_ns(note.freq);
		pwm_set_relative_duty_cycle(&pwm_state, 70, 100);
		pwm_state.enabled = true;
		pwm_apply_state(pwm_device, &pwm_state);
	}
	mod_timer(&timer, jiffies + msecs_to_jiffies(ms));
}

/* End of current note: ask the work for the next one */
static void note_timer(struct timer_list *t)
{
	unsigned long flags;

	spin_lock_irqsave(&lock, flags);
	if (buzzer_state == BUZZER_PLAYING)
		schedule_work(&work);
	spin_unlock_irqrestore(&lock, flags);
}

static irqreturn_t button_handler(int irq, void *dev_id)
{
	static unsigned long last;
	unsigned long flags;
	bool queue = false;

	if (time_before(jiffies, last + msecs_to_jiffies(100)))
		return IRQ_HANDLED;
	last = jiffies;

	spin_lock_irqsave(&lock, flags);
	if (buzzer_request == REQUEST_NONE) {
		switch (buzzer_state) {
		case BUZZER_STOPPED:
			buzzer_request = REQUEST_START;
			break;
		case BUZZER_PAUSED:
			buzzer_request = REQUEST_RESUME;
			break;
		default:
			buzzer_request = REQUEST_PAUSE;
			break;
		}
		queue = true;
	}
	spin_unlock_irqrestore(&lock, flags);

	if (queue)
		schedule_work(&work);
	return IRQ_HANDLED;
}

static ssize_t buzzer_write(struct file *f, const char __user *buf, size_t len, loff_t *off)
{
	struct music_step *tmp;
	unsigned long flags;
	unsigned int v;
	char *kbuf, *arg;
	ssize_t ret = len;

	if (len == 0 || len > BUZZER_MAX_INPUT)
		return -EINVAL;
	kbuf = memdup_user_nul(buf, len);
	if (IS_ERR(kbuf))
		return PTR_ERR(kbuf);
	arg = strim(kbuf);

	if (!strncmp(arg, "beat ", 5)) {
		if (kstrtouint(strim(arg + 5), 10, &v) || v < 1 || v > MAX_BEAT) {
			ret = -EINVAL;
		} else {
			spin_lock_irqsave(&lock, flags);
			beat = v;
			spin_unlock_irqrestore(&lock, flags);
		}
	} else if (!strncmp(arg, "music ", 6)) {
		tmp = kzalloc(PAGE_SIZE, GFP_KERNEL);
		if (!tmp) {
			ret = -ENOMEM;
		} else if (parse_melody(arg + 6, tmp)) {
			ret = -EINVAL;
		} else {
			spin_lock_irqsave(&lock, flags);
			if (buzzer_state == BUZZER_PLAYING || buzzer_request != REQUEST_NONE) {
				ret = -EBUSY;
			} else {
				memcpy(melody, tmp, PAGE_SIZE);
				next_note = melody;
			}
			spin_unlock_irqrestore(&lock, flags);
		}
		kfree(tmp);
	} else {
		ret = -EINVAL;
	}

	kfree(kbuf);
	return ret;
}

static ssize_t buzzer_read(struct file *f, char __user *buf, size_t len, loff_t *off)
{
	char tmp[32];
	unsigned long flags;
	int n;

	spin_lock_irqsave(&lock, flags);
	n = scnprintf(tmp, sizeof(tmp), "beat=%u\n", beat);
	spin_unlock_irqrestore(&lock, flags);
	return simple_read_from_buffer(buf, len, off, tmp, n);
}

static const struct file_operations buzzer_fops = {
	.owner = THIS_MODULE,
	.read = buzzer_read,
	.write = buzzer_write,
};

static struct miscdevice buzzer_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "buzzer",
	.fops = &buzzer_fops,
	.mode = 0666,
};

static int __init buzzer_init(void)
{
	struct gpio_desc *desc;
	int err;

	melody = vmalloc(PAGE_SIZE);
	if (!melody)
		return -ENOMEM;
	memset(melody, 0, PAGE_SIZE);
	memcpy(melody, default_melody, sizeof(default_melody));
	next_note = melody;

	INIT_WORK(&work, play_step);
	timer_setup(&timer, note_timer, 0);

	pwm_device = pwm_request(0, "pwmchip0");
	if (IS_ERR(pwm_device)) {
		err = PTR_ERR(pwm_device);
		goto err_mem;
	}
	pwm_init_state(pwm_device, &pwm_state);

	err = gpio_request(GPIO_BUTTON, "buzzer_button");
	if (err)
		goto err_pwm;
	desc = gpio_to_desc(GPIO_BUTTON);
	gpiod_direction_input(desc);
	button_irq = gpiod_to_irq(desc);

	err = request_irq(button_irq, button_handler, IRQF_TRIGGER_RISING, "buzzer_button", NULL);
	if (err)
		goto err_gpio;

	err = misc_register(&buzzer_misc);
	if (err)
		goto err_irq;
	return 0;

err_irq:
	free_irq(button_irq, NULL);
err_gpio:
	gpio_free(GPIO_BUTTON);
err_pwm:
	pwm_free(pwm_device);
err_mem:
	vfree(melody);
	return err;
}

static void __exit buzzer_exit(void)
{
	unsigned long flags;

	misc_deregister(&buzzer_misc);
	free_irq(button_irq, NULL);

	spin_lock_irqsave(&lock, flags);
	buzzer_state = BUZZER_STOPPED; /* neither timer nor work will go on */
	buzzer_request = REQUEST_NONE;
	spin_unlock_irqrestore(&lock, flags);

	cancel_work_sync(&work);
	del_timer_sync(&timer);

	pwm_disable(pwm_device);
	pwm_free(pwm_device);
	gpio_free(GPIO_BUTTON);
	vfree(melody);
}

module_init(buzzer_init);
module_exit(buzzer_exit);
