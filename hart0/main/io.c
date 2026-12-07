/* beat-hart0 M8: the J7 header (8 pins, GPIO43..50) for Linux.
 *
 * virtio GPIO (gpiochip0 in Linux): 8 lines named J7-1..J7-8; direction,
 * value and interrupts (edges and levels: gpiomon).  A line starts unused (no
 * direction): hart 0 drives nothing on the header until Linux asks.
 *
 * virtio I2C (/dev/i2c-0): a bus on J7-7 (SDA, GPIO49) and J7-8 (SCL,
 * GPIO50), 100 kHz, internal pull-ups (weak: add 4.7k to 3V3 for longer
 * wires).  It takes the two pins at its first transfer and keeps them; from
 * then on the GPIO device refuses them.  The messages of one Linux transfer
 * run as one bus transaction (repeated starts, one stop), up to the
 * controller's 8 commands: a write then a read (a register read) fits, a
 * longer transfer fails.  At most I2C_BUF data bytes per transfer.
 *
 * The protocols: include/uapi/linux/virtio_gpio.h and virtio_i2c.h, and the
 * Linux drivers (drivers/gpio/gpio-virtio.c, drivers/i2c/busses/i2c-virtio.c).
 *
 * Both devices are served in the virtio task; the GPIO interrupt handler only
 * notes the line and wakes that task.  Interrupts: Linux posts one eventq
 * buffer per line it wants to hear from (unmasked); an interrupt completes it
 * (status valid).  An edge with no buffer posted is remembered and reported
 * when the next one comes; a level turns its interrupt off until then (it
 * would fire without end), and on again with the next buffer. */
#include <string.h>
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "io.h"
#include "virtio.h"
#include "vring.h"

#define TAG		"io"
#define STATUS_DRIVER_OK 4
#define LINES		8
#define F_GPIO_IRQ	(1u << 0)	/* VIRTIO_GPIO_F_IRQ */
#define F_I2C_ZERO_LEN	(1u << 0)	/* VIRTIO_I2C_F_ZERO_LENGTH_REQUEST */
#define SDA_LINE	6		/* J7-7 */
#define SCL_LINE	7		/* J7-8 */
#define I2C_HZ		100000
#define I2C_TIMEOUT_MS	50
#define I2C_BUF		256		/* data bytes in one transfer */
#define I2C_OPS		8		/* the controller's command list */
#define MSGS		8		/* messages in one transfer */

enum { MSG_GET_NAMES = 1, MSG_GET_DIRECTION, MSG_SET_DIRECTION, MSG_GET_VALUE, MSG_SET_VALUE,
       MSG_IRQ_TYPE };
enum { DIR_NONE, DIR_OUT, DIR_IN };
enum { IRQ_NONE = 0, IRQ_RISING = 1, IRQ_FALLING = 2, IRQ_BOTH = 3, IRQ_HIGH = 4, IRQ_LOW = 8 };
enum { ST_OK, ST_ERR };			/* request status; also I2C's MSG_OK, MSG_ERR */
enum { EV_INVALID, EV_VALID };		/* eventq status */
#define I2C_FAIL_NEXT	1u
#define I2C_M_RD	2u

static const gpio_num_t s_pin[LINES] = { 43, 44, 45, 46, 47, 48, 49, 50 };
static const char s_names[] = "J7-1\0J7-2\0J7-3\0J7-4\0J7-5\0J7-6\0J7-7\0J7-8";	/* + its NUL */

struct line {
	uint8_t dir, irq, out;
	bool configured;		/* gpio_config done (the pin is a GPIO) */
	bool handler;			/* our interrupt handler is on the pin */
	bool held;			/* Linux's eventq buffer, waiting for an interrupt */
	bool latched;			/* an edge came while no buffer was held */
	uint16_t head;
	uint8_t *status;		/* the held buffer's status byte */
};

static struct line s_line[LINES];
static volatile uint32_t s_fired;	/* lines whose interrupt fired (the handler sets) */
static uint16_t s_ev_next;		/* our place in the eventq's avail ring */
static bool s_live, s_isr_service, s_ev_posted;
static bool s_i2c_on, s_i2c_failed;
static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_dev;

static uint16_t le16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t le32(const uint8_t *p) { return le16(p) | (uint32_t)le16(p + 2) << 16; }
static bool ours(unsigned i) { return !(s_i2c_on && (i == SDA_LINE || i == SCL_LINE)); }

/* ---- GPIO ---- */

static void on_irq(void *arg)
{
	unsigned i = (uintptr_t)arg;
	BaseType_t woken = pdFALSE;

	if (s_line[i].irq & (IRQ_HIGH | IRQ_LOW))
		gpio_intr_disable(s_pin[i]);	/* on again with Linux's next buffer */
	__atomic_fetch_or(&s_fired, 1u << i, __ATOMIC_RELAXED);
	virtio_kick_from_isr(&woken);
	if (woken)
		portYIELD_FROM_ISR();
}

/* Complete line l's held eventq buffer */
static void complete(struct ring *ev, struct line *l, uint8_t st)
{
	*l->status = st;
	put_used(ev, ev->used[1], l->head, 1);
	l->held = false;
	s_ev_posted = true;
}

static void set_dir(unsigned i, uint8_t dir)
{
	struct line *l = &s_line[i];
	gpio_num_t p = s_pin[i];

	if (!l->configured) {
		gpio_config_t c = { .pin_bit_mask = 1ull << p, .mode = GPIO_MODE_DISABLE };
		gpio_config(&c);	/* the pin's function: GPIO; no pulls, no interrupt */
		l->configured = true;
	}
	if (dir == DIR_OUT) {
		gpio_set_level(p, l->out);
		gpio_set_direction(p, GPIO_MODE_INPUT_OUTPUT);	/* (input: its value reads back) */
	} else {
		gpio_set_direction(p, dir == DIR_IN ? GPIO_MODE_INPUT : GPIO_MODE_DISABLE);
	}
	l->dir = dir;
}

static bool set_irq(unsigned i, uint32_t type, struct ring *ev)
{
	struct line *l = &s_line[i];
	gpio_num_t p = s_pin[i];
	gpio_int_type_t t;

	switch (type) {
	case IRQ_NONE:		t = GPIO_INTR_DISABLE; break;
	case IRQ_RISING:	t = GPIO_INTR_POSEDGE; break;
	case IRQ_FALLING:	t = GPIO_INTR_NEGEDGE; break;
	case IRQ_BOTH:		t = GPIO_INTR_ANYEDGE; break;
	case IRQ_HIGH:		t = GPIO_INTR_HIGH_LEVEL; break;
	case IRQ_LOW:		t = GPIO_INTR_LOW_LEVEL; break;
	default:		return false;
	}
	gpio_intr_disable(p);
	l->irq = type;
	l->latched = false;
	__atomic_fetch_and(&s_fired, ~(1u << i), __ATOMIC_RELAXED);
	if (type == IRQ_NONE) {
		gpio_set_intr_type(p, t);
		if (l->held && ev)
			complete(ev, l, EV_INVALID);
		return true;
	}
	if (!s_isr_service) {
		esp_err_t e = gpio_install_isr_service(0);	/* (the keyboard's may be there) */
		if (e != ESP_OK && e != ESP_ERR_INVALID_STATE)
			return false;
		s_isr_service = true;
	}
	if (!l->handler) {
		if (gpio_isr_handler_add(p, on_irq, (void *)(uintptr_t)i) != ESP_OK)
			return false;
		l->handler = true;
	}
	gpio_set_intr_type(p, t);
	if (type <= IRQ_BOTH || l->held)
		gpio_intr_enable(p);
	return true;
}

/* One request: the response written to res (cap bytes); its length */
static uint32_t request(const uint8_t *req, uint8_t *res, uint32_t cap, struct ring *ev)
{
	uint16_t type = le16(req), g = le16(req + 2);
	uint32_t val = le32(req + 4);

	res[0] = ST_ERR;
	res[1] = 0;
	if (type == MSG_GET_NAMES) {
		if (cap < 1 + sizeof(s_names))
			return 2;
		res[0] = ST_OK;
		memcpy(res + 1, s_names, sizeof(s_names));
		return 1 + sizeof(s_names);
	}
	if (g >= LINES)
		return 2;
	struct line *l = &s_line[g];
	switch (type) {
	case MSG_GET_DIRECTION:
		res[1] = ours(g) ? l->dir : DIR_NONE;
		break;
	case MSG_SET_DIRECTION:
		if (!ours(g) || val > DIR_IN)
			return 2;
		set_dir(g, val);
		break;
	case MSG_GET_VALUE:
		res[1] = gpio_get_level(s_pin[g]);
		break;
	case MSG_SET_VALUE:	/* (also before the line is an output: kept for then) */
		if (!ours(g) || val > 1)
			return 2;
		l->out = val;
		if (l->dir == DIR_OUT)
			gpio_set_level(s_pin[g], val);
		break;
	case MSG_IRQ_TYPE:
		if ((!ours(g) && val != IRQ_NONE) || !set_irq(g, val, ev))
			return 2;
		break;
	default:
		return 2;
	}
	res[0] = ST_OK;
	return 2;
}

/* The request queue: a request (device-readable) and its response (writable),
 * one descriptor each */
static bool serve_requests(struct beat_vq *q, struct ring *ev)
{
	struct ring r;
	bool any = false;

	if (!ring_get(q, &r))
		return false;
	for (;;) {
		uint16_t pos = r.used[1];
		if (r.avail[1] == pos)
			break;
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		uint16_t head = r.avail[2 + pos % r.num];
		uint32_t n = 0;
		if (head < r.num) {
			const struct vdesc *d0 = &r.desc[head];
			if (d0->len >= 8 && (d0->flags & (DESC_F_WRITE | DESC_F_NEXT)) == DESC_F_NEXT &&
			    d0->next < r.num) {
				const struct vdesc *d1 = &r.desc[d0->next];
				const uint8_t *req = ram(d0->addr, 8);
				uint8_t *res = ram(d1->addr, d1->len);
				if (req && res && (d1->flags & DESC_F_WRITE) && d1->len >= 2)
					n = request(req, res, d1->len, ev);
			}
		}
		put_used(&r, pos, head, n);
		any = true;
	}
	return any;
}

/* The event queue: Linux's buffers (line number; status byte), one per line */
static void serve_events(struct ring *ev)
{
	while (ev->avail[1] != s_ev_next) {
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		uint16_t head = ev->avail[2 + s_ev_next % ev->num];
		s_ev_next++;
		const struct vdesc *d0 = head < ev->num ? &ev->desc[head] : NULL;
		const struct vdesc *d1 = d0 && (d0->flags & DESC_F_NEXT) && d0->next < ev->num ?
			&ev->desc[d0->next] : NULL;
		const uint8_t *req = d1 && d0->len >= 2 && !(d0->flags & DESC_F_WRITE) ? ram(d0->addr, 2) : NULL;
		uint8_t *st = req && (d1->flags & DESC_F_WRITE) && d1->len >= 1 ? ram(d1->addr, 1) : NULL;
		if (!st) {
			put_used(ev, ev->used[1], head, 0);
			s_ev_posted = true;
			continue;
		}
		uint16_t g = le16(req);
		if (g >= LINES || s_line[g].held || !ours(g)) {
			*st = EV_INVALID;
			put_used(ev, ev->used[1], head, 1);
			s_ev_posted = true;
			continue;
		}
		struct line *l = &s_line[g];
		l->held = true;
		l->head = head;
		l->status = st;
		if (l->latched) {
			l->latched = false;
			complete(ev, l, EV_VALID);
		} else if (l->irq & (IRQ_HIGH | IRQ_LOW)) {
			gpio_intr_enable(s_pin[g]);	/* fires at once if the level is there */
		}
	}
}

/* Linux reset the device: lines back to unused, interrupts off */
static void gpio_reset(void)
{
	for (unsigned i = 0; i < LINES; i++) {
		struct line *l = &s_line[i];
		if (!ours(i))
			continue;
		gpio_intr_disable(s_pin[i]);
		if (l->irq)
			gpio_set_intr_type(s_pin[i], GPIO_INTR_DISABLE);
		if (l->dir != DIR_NONE)
			set_dir(i, DIR_NONE);
		l->irq = IRQ_NONE;
		l->held = l->latched = false;
	}
	s_fired = 0;
	s_ev_next = 0;
	s_live = false;
}

bool gpio_serve(struct beat_vdev *v)
{
	if (!(v->status & STATUS_DRIVER_OK)) {
		if (s_live)
			gpio_reset();
		return false;
	}
	s_live = true;
	s_ev_posted = false;
	struct ring evr, *ev = (v->driver_features[0] & F_GPIO_IRQ) && ring_get(&v->vq[1], &evr) ? &evr : NULL;
	bool any = serve_requests(&v->vq[0], ev);
	if (s_i2c_on)	/* the I2C bus took J7-7 and J7-8 */
		for (unsigned i = SDA_LINE; i <= SCL_LINE; i++)
			if (s_line[i].held && ev)
				complete(ev, &s_line[i], EV_INVALID);
	if (ev)
		serve_events(ev);
	uint32_t f = __atomic_exchange_n(&s_fired, 0, __ATOMIC_RELAXED);
	for (unsigned i = 0; f; i++, f >>= 1) {
		struct line *l = &s_line[i];
		if (!(f & 1) || l->irq == IRQ_NONE || !ours(i))
			continue;
		if (l->held && ev)
			complete(ev, l, EV_VALID);
		else if (l->irq <= IRQ_BOTH)
			l->latched = true;
	}
	return any || s_ev_posted;
}

/* ---- I2C ---- */

struct imsg {
	uint16_t head;
	uint8_t addr;			/* 7-bit */
	bool rd, ok;
	uint8_t *data;			/* in Linux's RAM */
	uint32_t len;
	uint8_t *status;		/* in Linux's RAM (NULL: none found) */
	uint8_t *bounce;		/* in ours */
};

/* The bus, at the first transfer: it takes J7-7 and J7-8 from the GPIO device */
static bool i2c_claim(void)
{
	if (s_i2c_on || s_i2c_failed)
		return s_i2c_on;
	for (unsigned i = SDA_LINE; i <= SCL_LINE; i++) {
		struct line *l = &s_line[i];
		gpio_intr_disable(s_pin[i]);
		if (l->handler) {
			gpio_isr_handler_remove(s_pin[i]);
			l->handler = false;
		}
		gpio_set_intr_type(s_pin[i], GPIO_INTR_DISABLE);
		l->irq = IRQ_NONE;
		l->latched = false;
		l->dir = DIR_NONE;
	}
	i2c_master_bus_config_t bc = {
		.i2c_port = -1,		/* a free controller (the keyboard has one) */
		.sda_io_num = s_pin[SDA_LINE],
		.scl_io_num = s_pin[SCL_LINE],
		.clk_source = I2C_CLK_SRC_DEFAULT,
		.glitch_ignore_cnt = 7,
		.flags.enable_internal_pullup = true,
	};
	/* the address byte is ours (each message's own): the device has none */
	i2c_device_config_t dc = {
		.dev_addr_length = I2C_ADDR_BIT_LEN_7,
		.device_address = I2C_DEVICE_ADDRESS_NOT_USED,
		.scl_speed_hz = I2C_HZ,
	};
	esp_err_t e = i2c_new_master_bus(&bc, &s_bus);
	if (e == ESP_OK)
		e = i2c_master_bus_add_device(s_bus, &dc, &s_dev);
	if (e != ESP_OK) {
		ESP_LOGE(TAG, "i2c: %s", esp_err_to_name(e));
		s_i2c_failed = true;
		return false;
	}
	s_i2c_on = true;
	virtio_kick();		/* the GPIO device lets go of the two lines */
	return true;
}

/* One message's chain: out header (readable), the data (readable for a
 * write, writable for a read; none if empty), in header (writable) */
static bool parse(const struct ring *r, uint16_t head, struct imsg *m, uint32_t *flags)
{
	const struct vdesc *d[3];
	unsigned n = 0;

	memset(m, 0, sizeof(*m));
	m->head = head;
	*flags = 0;
	for (uint16_t i = head;; i = r->desc[i].next) {
		if (i >= r->num || n == 3)
			return false;
		d[n++] = &r->desc[i];
		if (!(r->desc[i].flags & DESC_F_NEXT))
			break;
	}
	const struct vdesc *last = d[n - 1];
	if ((last->flags & DESC_F_WRITE) && last->len >= 1)
		m->status = ram(last->addr, 1);
	if (n < 2 || (d[0]->flags & DESC_F_WRITE) || d[0]->len < 8)
		return true;			/* (not ok) */
	const uint8_t *hdr = ram(d[0]->addr, 8);
	if (!hdr)
		return true;
	uint16_t a = le16(hdr);
	*flags = le32(hdr + 4);
	m->addr = a >> 1;
	m->rd = *flags & I2C_M_RD;
	if (n == 3) {
		bool w = d[1]->flags & DESC_F_WRITE;
		if (w != m->rd || !d[1]->len || d[1]->len > I2C_BUF || !(m->data = ram(d[1]->addr, d[1]->len)))
			return true;
		m->len = d[1]->len;
	}
	m->ok = m->status && !(a & 1) && m->addr <= 0x7f;
	return true;
}

/* A whole transfer: one bus transaction; every message gets its status */
static void run(struct imsg *m, unsigned k)
{
	static uint8_t buf[I2C_BUF], abyte[MSGS];	/* internal RAM */
	i2c_operation_job_t op[I2C_OPS];
	unsigned n = 0, used = 0;
	bool ok = k > 0;

	for (unsigned i = 0; ok && i < k; i++) {
		struct imsg *x = &m[i];
		unsigned need = 2 + (x->len ? (x->rd && x->len > 1 ? 2 : 1) : 0) + (i == k - 1);
		if (!x->ok || n + need > I2C_OPS || used + x->len > I2C_BUF) {
			ok = false;
			break;
		}
		op[n++] = (i2c_operation_job_t){ .command = I2C_MASTER_CMD_START };
		abyte[i] = x->addr << 1 | x->rd;
		op[n++] = (i2c_operation_job_t){ .command = I2C_MASTER_CMD_WRITE,
			.write = { .ack_check = true, .data = &abyte[i], .total_bytes = 1 } };
		if (x->len) {
			x->bounce = buf + used;
			used += x->len;
			if (!x->rd) {
				memcpy(x->bounce, x->data, x->len);
				op[n++] = (i2c_operation_job_t){ .command = I2C_MASTER_CMD_WRITE,
					.write = { .ack_check = true, .data = x->bounce, .total_bytes = x->len } };
			} else {	/* ACK every byte but the last */
				if (x->len > 1)
					op[n++] = (i2c_operation_job_t){ .command = I2C_MASTER_CMD_READ,
						.read = { .ack_value = I2C_ACK_VAL, .data = x->bounce,
							  .total_bytes = x->len - 1 } };
				op[n++] = (i2c_operation_job_t){ .command = I2C_MASTER_CMD_READ,
					.read = { .ack_value = I2C_NACK_VAL, .data = x->bounce + x->len - 1,
						  .total_bytes = 1 } };
			}
		}
	}
	if (ok) {
		op[n++] = (i2c_operation_job_t){ .command = I2C_MASTER_CMD_STOP };
		ok = i2c_claim();
	}
	if (ok) {
		esp_err_t e = i2c_master_execute_defined_operations(s_dev, op, n, I2C_TIMEOUT_MS);
		if (e == ESP_ERR_TIMEOUT)
			i2c_master_bus_reset(s_bus);	/* a device holding the bus */
		ok = e == ESP_OK;
	}
	for (unsigned i = 0; i < k; i++) {
		if (ok && m[i].rd && m[i].len)
			memcpy(m[i].data, m[i].bounce, m[i].len);
		if (m[i].status)
			*m[i].status = ok ? ST_OK : ST_ERR;
	}
}

bool i2c_serve(struct beat_vdev *v)
{
	struct ring r;
	bool any = false;

	if (!(v->status & STATUS_DRIVER_OK) || !ring_get(&v->vq[0], &r))
		return false;
	for (;;) {
		uint16_t pos = r.used[1], avail = r.avail[1];
		if (avail == pos)
			break;
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		/* one transfer: its messages up to one without FAIL_NEXT */
		struct imsg m[MSGS];
		unsigned k = 0;
		bool whole = false;
		while ((uint16_t)(pos + k) != avail && k < MSGS) {
			uint32_t flags;
			parse(&r, r.avail[2 + (uint16_t)(pos + k) % r.num], &m[k], &flags);
			k++;
			if (!(flags & I2C_FAIL_NEXT)) {
				whole = true;
				break;
			}
		}
		if (!whole && k < MSGS)
			break;		/* Linux has not queued all of it yet */
		if (!whole)
			m[0].ok = false;	/* longer than we take: it fails */
		run(m, k);
		for (unsigned i = 0; i < k; i++)
			put_used(&r, pos + i, m[i].head, (m[i].rd ? m[i].len : 0) + 1);
		any = true;
	}
	return any;
}

void io_publish(struct beat_vdev *gpio, struct beat_vdev *i2c)
{
	uint16_t ngpio = LINES;
	uint32_t names = sizeof(s_names);

	memset(gpio->config, 0, sizeof(gpio->config));
	memcpy(&gpio->config[0], &ngpio, 2);	/* struct virtio_gpio_config */
	memcpy(&gpio->config[4], &names, 4);
	gpio->features[0] = F_GPIO_IRQ;
	gpio->features[1] = F_HI_VERSION_1;
	gpio->vq[0].num_max = VQ_NUM;		/* requests */
	gpio->vq[1].num_max = VQ_NUM;		/* events (interrupts) */
	__atomic_store_n(&gpio->device_id, VIRTIO_ID_GPIO, __ATOMIC_RELEASE);

	memset(i2c->config, 0, sizeof(i2c->config));
	i2c->features[0] = F_I2C_ZERO_LEN;
	i2c->features[1] = F_HI_VERSION_1;
	i2c->vq[0].num_max = VQ_NUM;
	__atomic_store_n(&i2c->device_id, VIRTIO_ID_I2C, __ATOMIC_RELEASE);
	ESP_LOGI(TAG, "J7: 8 GPIO lines, I2C on J7-7/J7-8 (both unused until Linux asks)");
}
