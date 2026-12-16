/*
 * A touch screen on I2C: a Synaptics controller that speaks TouchComm ("TCM": the S3908 of the OnePlus 9 Pro and its
 * relatives; the protocol as this file knows it: board/syna_tcm_report.h), as a source of touches for
 * /dev/hakios-touch (sys/board/input.h). Where the chip is, its address, its interrupt and reset, its supplies and
 * the largest coordinates are the board's touch-i2c { } (board/board.h), on a board that lists "touch-s3908".
 *
 * NOT YET SEEN WORKING ON A PHONE. Its shape is board/ft5x06.c's: the bus driven by hand on two pins
 * (board/i2c_gpio.h), the interrupt line looked at, never taken; up to one regulator asked of RPMh and two pins that
 * switch the chip's supplies.
 *
 * What is written to the chip: four commands, each of which only reads something or starts the firmware that is
 * already in it -- identify (0x02), get the application's information (0x20), get the touch report's
 * configuration (0x25), and, only for a chip that says it is in its boot loader, run the application firmware
 * (0x14). NOTHING IS WRITTEN TO ITS FLASH and no firmware is uploaded: the S3908 keeps its own.
 *
 *   touchscreen=1   the chip powered, reset and identified, then its reports read and its touches posted
 *   touchscreen=-1  only looks: the pins as found, and the chip asked who it is as it was left (nothing powered)
 *   touch_flip=N    bit 0 mirrors the touches left to right, bit 1 top to bottom (as the other touch drivers)
 *   syna_trace=N    the first N messages the chip sends, in hex, in the log (default 24)
 *
 * The log's lines all begin "syna_tcm: ", so that loader_show_log=syna_tcm shows them alone.
 *
 * Power, as the phone's device tree and OnePlus' driver have it (NOT SURE of the order or the times): the I/O
 * supply's pin (1.8 V) high, the analog supply asked of RPMh and its pin high, 10 ms, the reset held low 10 ms and
 * let go, and then the chip says who it is (the identify report) within some 200 ms.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/systm.h>

#include "kernel.h"
#include "board.h"
#include "log.h"
#include "syna_tcm_report.h"

static vm_offset_t tlmm, rsc, cmd_db;

static bool leaving, busy, on_bus;
static bool started;

HAKIOS_DEFINE_SAY(!__atomic_load_n(&leaving, __ATOMIC_SEQ_CST) && ml_get_interrupts_enabled())

#include "mmio.h"
#include "time.h"

#define wait_ms(ms)             hakios_wait_ms((ms), __atomic_load_n(&leaving, __ATOMIC_SEQ_CST))

static void __attribute__((unused))
syna_wait_us(uint32_t us)
{
	if (__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		spin_us(us);
	} else {
		sleep_us(us);
	}
}

#define POLL_MS                 8       /* the interrupt line looked at 125 times a second */
#define IDLE_LOOKS              25      /* ... and the chip read every 25th look whatever the line says */
#define LIFT_US                 250000  /* nothing believable for so long with a finger down: lifted */
#define TROUBLE_LOOKS           250     /* so many failed reads in a row: the chip is reset */
#define TROUBLE_RESETS          3
#define SUPPLY_SETTLE_MS        10
#define RESET_LOW_MS            10
#define RESET_WAIT_MS           200
#define ANSWER_WAIT_MS          1000    /* how long an answer to a command is waited for */
#define MESSAGE_MAX             512     /* the longest message read; longer ones are read up to this and the rest dropped */

/* ---- pins (TLMM) ------------------------------------------------------------------------------------- */

#define TLMM_PHYS               (hakios_board()->pins.tlmm)
#define HAKIOS_TLMM             tlmm
#include "tlmm.h"

#define WIRED                   (&hakios_board()->touch_i2c)
#define PIN_SDA                 ((unsigned)WIRED->sda)
#define PIN_SCL                 ((unsigned)WIRED->scl)
#define PIN_INT                 ((unsigned)WIRED->interrupt)
#define PIN_RESET               ((unsigned)WIRED->reset)
#define PIN_AVDD                ((unsigned)WIRED->analog_enable)
#define HAS_AVDD                (WIRED->analog_enable >= 0)
#define PIN_IOVDD               ((unsigned)WIRED->io_enable)
#define HAS_IOVDD               (WIRED->io_enable >= 0)
#define ADDRESS                 (WIRED->address)

static void
show_pin(unsigned pin, const char *what)
{
	uint32_t cfg = rd(GPIO_CFG(pin)), io = rd(GPIO_IO(pin));

	say("syna_tcm: gpio%u (%s): function %u, pull %u, %u mA, %s, reads %u\n", pin, what, (cfg >> 2) & 15, cfg & 3,
	    (((cfg >> 6) & 7) + 1) * 2, (cfg & CFG_OUTPUT) ? (io & 2 ? "drives high" : "drives low") : "input", io & 1);
}

/* the pins' two registers as they are, in hex: whether what was written took */
static void
show_regs(const char *when)
{
	say("syna_tcm: %s: cfg/io gpio%u %x/%x, gpio%u %x/%x, gpio%u %x/%x\n", when, PIN_SDA, rd(GPIO_CFG(PIN_SDA)),
	    rd(GPIO_IO(PIN_SDA)), PIN_SCL, rd(GPIO_CFG(PIN_SCL)), rd(GPIO_IO(PIN_SCL)), PIN_INT, rd(GPIO_CFG(PIN_INT)),
	    rd(GPIO_IO(PIN_INT)));
	say("syna_tcm: %s: cfg/io gpio%u %x/%x, gpio%u %x/%x, gpio%u %x/%x\n", when, PIN_RESET, rd(GPIO_CFG(PIN_RESET)),
	    rd(GPIO_IO(PIN_RESET)), HAS_AVDD ? PIN_AVDD : 0, HAS_AVDD ? rd(GPIO_CFG(PIN_AVDD)) : 0,
	    HAS_AVDD ? rd(GPIO_IO(PIN_AVDD)) : 0, HAS_IOVDD ? PIN_IOVDD : 0, HAS_IOVDD ? rd(GPIO_CFG(PIN_IOVDD)) : 0,
	    HAS_IOVDD ? rd(GPIO_IO(PIN_IOVDD)) : 0);
}

/*
 * A pin the SoC can give to its low-power island (an "eGPIO": bit 11 of its configuration says so, as GPIO 197
 * of the SM8350 reads, 0xa00) is the island's until bit 12 is set: before it, what is written to the pin's output
 * does not reach it (it read 0 driven high, 15.12). Linux's pinctrl-msm sets the bit whenever it gives such a pin
 * a function of its own (egpio_present 11, egpio_enable 12).
 */
#define CFG_EGPIO_PRESENT       (1u << 11)
#define CFG_EGPIO_ENABLE        (1u << 12)

static void
egpio_claim(unsigned pin)
{
	uint32_t cfg = rd(GPIO_CFG(pin));

	if ((cfg & CFG_EGPIO_PRESENT) && !(cfg & CFG_EGPIO_ENABLE)) {
		wr(GPIO_CFG(pin), cfg | CFG_EGPIO_ENABLE);
		say("syna_tcm: gpio%u is one the low-power island may have: taken (configuration 0x%x, now 0x%x)\n", pin, cfg,
		    rd(GPIO_CFG(pin)));
	}
}

static void
show_pins(void)
{
	say("syna_tcm: step 1: the pins as they were found\n");
	show_pin(PIN_SDA, "I2C data");
	show_pin(PIN_SCL, "I2C clock");
	show_pin(PIN_INT, "interrupt");
	show_pin(PIN_RESET, "reset");
	if (HAS_AVDD) {
		show_pin(PIN_AVDD, "analog supply's switch");
	}
	if (HAS_IOVDD) {
		show_pin(PIN_IOVDD, "I/O supply's switch");
	}
}

/* ---- the supplies (RPMh) ---------------------------------------------------------------------------------- */

#define CMD_DB_PHYS             (hakios_board()->rpmh.cmd_db)
#define CMD_DB_SIZE             (hakios_board()->rpmh.cmd_db_size)
#define RSC_PHYS                (hakios_board()->rpmh.rsc)
#define RSC_SIZE                0x10000UL
#define sleep_us syna_wait_us
#include "rpmh.h"
#undef sleep_us

#define VRM_VOLTAGE             0
#define VRM_ENABLE              4
#define VRM_MODE                8
#define VRM_MODE_LDO_HPM        7
#define IO_MILLIVOLTS           1800

#include "cmd_db.h"

static uint32_t
rpmh_address(const char *name)
{
	const struct cmd_db_header *db = (const struct cmd_db_header *)cmd_db;

	if (db == NULL || rsc == 0) {
		say("syna_tcm: RPMh or its command database is not mapped\n");
		return 0;
	}
	if (!hakios_cmd_db_valid(db)) {
		say("syna_tcm: no command database\n");
		return 0;
	}
	return hakios_cmd_db_address(db, CMD_DB_SIZE, name);
}

static bool
rpmh_write(const uint32_t *address, const uint32_t *data, unsigned count)
{
	bool locking = !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST);
	const char *problem;

	if (locking) {
		hakios_rpmh_lock();
	}
	problem = hakios_rpmh_send_rsc(rsc, hakios_board()->rpmh.tcs_offset, address, data, count);
	if (locking) {
		hakios_rpmh_unlock();
	}
	if (problem != NULL) {
		say("syna_tcm: RPMh: %s\n", problem);
	}
	return problem == NULL;
}

static uint32_t io_supply_at, analog_supply_at;

static bool
supply_on(const char *name, uint32_t millivolts, uint32_t *asked)
{
	uint32_t base = rpmh_address(name);
	uint32_t address[3] = { base + VRM_VOLTAGE, base + VRM_ENABLE, base + VRM_MODE };
	uint32_t data[3] = { millivolts, 1, VRM_MODE_LDO_HPM };

	if (base == 0 || (base >> 16 & 0xf) != 4) {
		say("syna_tcm: no RPMh regulator %s (address 0x%x)\n", name, base);
		return false;
	}
	say("syna_tcm: regulator %s at 0x%x: %u mV\n", name, base, millivolts);
	*asked = base;
	return rpmh_write(address, data, 3);
}

static void
supply_off(const char *name, uint32_t *asked)
{
	uint32_t address = *asked + VRM_ENABLE, off = 0;

	if (*asked == 0) {
		return;
	}
	*asked = 0;
	say("syna_tcm: regulator %s: vote withdrawn\n", name);
	(void)rpmh_write(&address, &off, 1);
}

/* ---- I2C by hand -------------------------------------------------------------------------------------------- */

#include "i2c_gpio.h"

static struct i2c_gpio i2c_bus;
static const char not_at_rest[] = "the I2C bus is not at rest", not_acknowledged[] = "nobody acknowledged";
static const char *failed = not_acknowledged;
static unsigned refusals_said;
static uint32_t bus_found_cfg[2], bus_found_io[2];
static bool bus_found;
static void bus_record(void);
static uint32_t bus_original_cfg[2], bus_original_io[2];       /* as the run found them, for power_off() */
static bool bus_pulled_up;

/*
 * The bus's two lines as inputs with their pull-ups from bring-up on, and given back so between transactions: the
 * phone's own I2C pins have the SoC's pull-ups (the tree's qupv3_se4_i2c_active: bias-pull-up) and no others, and
 * found pulled down as they were, a take's 5 us were no time for a weak pull-up to raise them.
 */
static void
bus_pull_up(void)
{
	bus_record();
	if (!bus_pulled_up) {
		for (unsigned i = 0; i < 2; i++) {
			bus_original_cfg[i] = bus_found_cfg[i];
			bus_original_io[i] = bus_found_io[i];
		}
		bus_pulled_up = true;
	}
	for (unsigned i = 0; i < 2; i++) {
		unsigned pin = i == 0 ? PIN_SDA : PIN_SCL;

		wr(GPIO_IO(pin), 0);
		wr(GPIO_CFG(pin), CFG_PULL_UP);
		bus_found_cfg[i] = rd(GPIO_CFG(pin));
		bus_found_io[i] = 0;
	}
}

static void
bus_record(void)
{
	if (__atomic_load_n(&bus_found, __ATOMIC_SEQ_CST)) {
		return;
	}
	bus_found_cfg[0] = rd(GPIO_CFG(i2c_bus.sda));
	bus_found_cfg[1] = rd(GPIO_CFG(i2c_bus.scl));
	bus_found_io[0] = rd(GPIO_IO(i2c_bus.sda));
	bus_found_io[1] = rd(GPIO_IO(i2c_bus.scl));
	__atomic_store_n(&bus_found, true, __ATOMIC_SEQ_CST);
}

static void
bus_give_back(void)
{
	for (unsigned i = 0; i < 2; i++) {
		i2c_bus.found_cfg[i] = bus_found_cfg[i];
		i2c_bus.found_io[i] = bus_found_io[i];
	}
	i2c_gpio_give_back(&i2c_bus);
	__atomic_store_n(&on_bus, false, __ATOMIC_SEQ_CST);
}

static bool
bus_take(void)
{
	bus_record();
	__atomic_store_n(&on_bus, true, __ATOMIC_SEQ_CST);
	if (i2c_gpio_take(&i2c_bus)) {
		return true;
	}
	{
		/* (i2c_gpio_take() gave them back: let go again, a moment, and read while pulled up) */
		unsigned sda, scl;

		i2c_gpio_line(PIN_SDA, true);
		i2c_gpio_line(PIN_SCL, true);
		spin_us(200);
		sda = i2c_gpio_level(PIN_SDA);
		scl = i2c_gpio_level(PIN_SCL);
		bus_give_back();
		if (refusals_said++ < 4) {
			say("syna_tcm: the I2C bus is not at rest (pulled up, after 200 us gpio%u reads %u, gpio%u reads %u): not "
			    "touched\n", PIN_SDA, sda, PIN_SCL, scl);
		}
	}
	failed = not_at_rest;
	return false;
}

/* A command: its code, the payload's length, the payload (none here), in one write. */
static bool
command_write(uint8_t command)
{
	bool answered;

	if (!bus_take()) {
		return false;
	}
	i2c_gpio_start(&i2c_bus);
	answered = i2c_gpio_write(&i2c_bus, (uint8_t)(ADDRESS << 1)) && i2c_gpio_write(&i2c_bus, command) &&
	    i2c_gpio_write(&i2c_bus, 0) && i2c_gpio_write(&i2c_bus, 0);
	i2c_gpio_stop(&i2c_bus);
	bus_give_back();
	if (!answered) {
		failed = not_acknowledged;
	}
	return answered;
}

/*
 * One message, read in one transaction: the header's four bytes, and then as many more as it says (and the
 * padding byte), told to the chip byte by byte in the acknowledgements. *code is the status or report code, *length
 * the payload's length (the bytes kept: at most MESSAGE_MAX), *marker the header's first byte, *pad the byte after the
 * payload.
 */
static bool
message_read(uint8_t *code, uint8_t *payload, unsigned *length, uint8_t *marker, uint8_t *pad)
{
	uint8_t header[4];
	unsigned said = 0;
	bool answered;

	*length = 0;
	*pad = 0;
	if (!bus_take()) {
		return false;
	}
	i2c_gpio_start(&i2c_bus);
	answered = i2c_gpio_write(&i2c_bus, (uint8_t)(ADDRESS << 1 | 1));
	if (answered) {
		for (unsigned i = 0; i < 4; i++) {
			bool more;
			uint8_t byte = 0;

			for (int bit = 7; bit >= 0; bit--) {
				byte = (uint8_t)(byte << 1 | i2c_gpio_bit(&i2c_bus, true));
			}
			header[i] = byte;
			said = header[2] | (unsigned)(i == 3 ? byte : 0) << 8;
			/* after the header: more only for a message that has a payload (and its padding) */
			more = i < 3 || (header[0] == TCM_MARKER && said != 0 && said <= MESSAGE_MAX &&
			    header[1] != TCM_STATUS_CONTINUED);
			i2c_gpio_bit(&i2c_bus, !more);
		}
		*marker = header[0];
		*code = header[1];
		/*
		 * A "continued read" (0x03) is what the chip answers a read past the message it had: its length is the padding
		 * it sends then (0x5a5a), not a message. Read through, it was 23 kB at a time over this bus, two seconds of a
		 * core spun each, and the screen stalled (15.12): the header alone is taken, and so for anything longer than a
		 * message can be.
		 */
		if (header[0] == TCM_MARKER && said != 0 && said <= MESSAGE_MAX && header[1] != TCM_STATUS_CONTINUED) {
			for (unsigned i = 0; i < said; i++) {
				payload[i] = i2c_gpio_read(&i2c_bus, true);
			}
			*pad = i2c_gpio_read(&i2c_bus, false);
			*length = said;
		}
	}
	i2c_gpio_stop(&i2c_bus);
	bus_give_back();
	if (!answered) {
		failed = not_acknowledged;
	}
	return answered;
}

/* ---- what the chip says ------------------------------------------------------------------------------------ */

static uint32_t trace = 24;
static unsigned traced;

static void
trace_message(const char *why, uint8_t code, const uint8_t *payload, unsigned length, uint8_t pad)
{
	char hex[3 * 48 + 1];
	unsigned n = 0;

	if (traced >= trace) {
		return;
	}
	traced++;
	for (unsigned i = 0; i < length && i < 48; i++) {
		n += (unsigned)snprintf(hex + n, sizeof(hex) - n, "%02x ", payload[i]);
	}
	hex[n] = 0;
	say("syna_tcm: %s: code 0x%02x, %u bytes%s: %s(pad 0x%02x)\n", why, code, length, length > 48 ? " (the first 48)" : "",
	    hex, pad);
}

static uint8_t message[MESSAGE_MAX];
static uint8_t report_config[MESSAGE_MAX];
static unsigned report_config_length;
static uint32_t panel_x, panel_y;
static uint8_t mode = 0xff;

static void
take_identify(const uint8_t *payload, unsigned length)
{
	char part[17];

	if (length < 2) {
		say("syna_tcm: an identify report of %u bytes\n", length);
		return;
	}
	mode = payload[1];
	for (unsigned i = 0; i < 16; i++) {
		uint8_t c = 2 + i < length ? payload[2 + i] : 0;

		part[i] = c >= 0x20 && c < 0x7f ? (char)c : (c == 0 ? 0 : '?');
	}
	part[16] = 0;
	say("syna_tcm: identity: protocol version %u, mode 0x%02x (%s), part \"%s\", build %u\n", payload[0], payload[1],
	    payload[1] == TCM_MODE_APPLICATION ? "the application firmware" :
	    payload[1] == TCM_MODE_BOOTLOADER ? "the boot loader" : "not one this driver knows", part,
	    length >= 22 ? (unsigned)(payload[18] | payload[19] << 8 | payload[20] << 16 | (uint32_t)payload[21] << 24) : 0);
}

/*
 * The answer to `command': reports that come meanwhile are said and dropped (an identify report taken). True with
 * the payload in message[] and its length in *length for an answer of status OK.
 */
static bool
command(uint8_t command_code, const char *name, unsigned *length)
{
	uint8_t code = 0, marker = 0, pad = 0;
	uint64_t until;

	say("syna_tcm: command 0x%02x (%s)\n", command_code, name);
	if (!command_write(command_code)) {
		say("syna_tcm: command 0x%02x not written: %s\n", command_code, failed);
		return false;
	}
	until = now_us() + ANSWER_WAIT_MS * 1000ull;
	while (now_us() < until && !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		wait_ms(2);
		if (!message_read(&code, message, length, &marker, &pad)) {
			continue;
		}
		if (marker != TCM_MARKER || code == TCM_STATUS_IDLE || code == TCM_STATUS_BUSY || code == TCM_STATUS_CONTINUED) {
			continue;
		}
		trace_message(name, code, message, *length, pad);
		if (code == TCM_REPORT_IDENTIFY) {
			take_identify(message, *length);
			continue;
		}
		if (code >= 0x10) {
			continue;               /* (a report: not the answer) */
		}
		if (code != TCM_STATUS_OK) {
			say("syna_tcm: command 0x%02x answered status 0x%02x\n", command_code, code);
			return false;
		}
		return true;
	}
	say("syna_tcm: command 0x%02x: no answer in %u ms (the last read: marker 0x%02x, code 0x%02x)\n", command_code,
	    ANSWER_WAIT_MS, marker, code);
	return false;
}

/* The chip asked who it is, its application's information and its touch report's layout. True: reports can be read. */
static bool
identify(void)
{
	unsigned length = 0;

	if (!command(TCM_CMD_IDENTIFY, "identify", &length)) {
		return false;
	}
	take_identify(message, length);
	if (mode == TCM_MODE_BOOTLOADER) {
		say("syna_tcm: in its boot loader: asked to run its application firmware\n");
		if (!command(TCM_CMD_RUN_APP, "run the application firmware", &length)) {
			return false;
		}
		wait_ms(RESET_WAIT_MS);
		if (!command(TCM_CMD_IDENTIFY, "identify", &length)) {
			return false;
		}
		take_identify(message, length);
	}
	if (mode != TCM_MODE_APPLICATION) {
		say("syna_tcm: the chip does not run its application firmware (mode 0x%02x): its reports are not read\n", mode);
		return false;
	}
	if (command(TCM_CMD_GET_APP_INFO, "the application's information", &length)) {
		if (length >= 38) {
			uint32_t x = message[32] | message[33] << 8, y = message[34] | message[35] << 8;
			uint32_t objects = message[36] | message[37] << 8;

			say("syna_tcm: application: version %u, status %u, largest x %u, y %u, %u objects\n", message[0] | message[1] << 8,
			    message[2] | message[3] << 8, x, y, objects);
			if (x != 0 && y != 0) {
				if (x != panel_x || y != panel_y) {
					say("syna_tcm: the chip's coordinates (%u x %u) taken over the board's (%u x %u)\n", x, y, panel_x, panel_y);
				}
				panel_x = x;
				panel_y = y;
			}
		} else {
			say("syna_tcm: the application's information is %u bytes: not read\n", length);
		}
	}
	if (!command(TCM_CMD_GET_REPORT_CFG, "the touch report's configuration", &length) || length == 0) {
		say("syna_tcm: no touch report configuration: the reports are only traced\n");
		report_config_length = 0;
		return true;
	}
	memcpy(report_config, message, length);
	report_config_length = length;
	{
		char hex[3 * 64 + 1];
		unsigned n = 0;

		for (unsigned i = 0; i < length && i < 64; i++) {
			n += (unsigned)snprintf(hex + n, sizeof(hex) - n, "%02x ", report_config[i]);
		}
		hex[n] = 0;
		say("syna_tcm: touch report configuration, %u bytes: %s\n", length, hex);
	}
	return true;
}

/* ---- touches ------------------------------------------------------------------------------------------------ */

static uint32_t flip;
static struct { bool down; uint32_t x, y; } contact[SYNA_TCM_OBJECTS];
static struct { uint32_t looks, reports, bad, reads_failed, positions, other; } seen;

static unsigned
fingers_down(void)
{
	unsigned down = 0;

	for (unsigned id = 0; id < SYNA_TCM_OBJECTS; id++) {
		down += contact[id].down;
	}
	return down;
}

static void
report(const struct syna_tcm_frame *frame)
{
	for (uint32_t id = 0; id < SYNA_TCM_OBJECTS; id++) {
		uint32_t x, y;

		if (!(frame->active & (1u << id))) {
			if (contact[id].down) {
				hakios_touch_post(HAKIOS_TOUCH_UP, id, contact[id].x, contact[id].y);
				contact[id].down = false;
			}
			continue;
		}
		x = (uint32_t)frame->x[id] * 65535 / panel_x;
		y = (uint32_t)frame->y[id] * 65535 / panel_y;
		if (flip & 1) {
			x = 65535 - x;
		}
		if (flip & 2) {
			y = 65535 - y;
		}
		if (!contact[id].down) {
			if (seen.positions < 40) {
				say("syna_tcm: finger %u down at %u, %u (of %u x %u)\n", id, frame->x[id], frame->y[id], panel_x, panel_y);
			}
			hakios_touch_post(HAKIOS_TOUCH_DOWN, id, x, y);
		} else if (contact[id].x != x || contact[id].y != y) {
			hakios_touch_post(HAKIOS_TOUCH_MOVE, id, x, y);
		}
		contact[id].down = true;
		contact[id].x = x;
		contact[id].y = y;
		seen.positions++;
	}
}

static void
release(void)
{
	const struct syna_tcm_frame nobody = { 0 };

	report(&nobody);
}

/* ---- power ---------------------------------------------------------------------------------------------------- */

#define KEPT_PINS               4
static unsigned pin_number[KEPT_PINS];
static uint32_t pin_found_cfg[KEPT_PINS], pin_found_io[KEPT_PINS];
static unsigned pins_kept;
static bool powered;

static void
pins_record(void)
{
	pins_kept = 0;
	pin_number[pins_kept++] = PIN_RESET;
	pin_number[pins_kept++] = PIN_INT;
	if (HAS_AVDD) {
		pin_number[pins_kept++] = PIN_AVDD;
	}
	if (HAS_IOVDD) {
		pin_number[pins_kept++] = PIN_IOVDD;
	}
	for (unsigned i = 0; i < pins_kept; i++) {
		pin_found_cfg[i] = rd(GPIO_CFG(pin_number[i]));
		pin_found_io[i] = rd(GPIO_IO(pin_number[i]));
	}
	__atomic_store_n(&powered, true, __ATOMIC_SEQ_CST);
}

static void
power_off(void)
{
	if (!__atomic_load_n(&powered, __ATOMIC_SEQ_CST)) {
		return;
	}
	gpio_output(PIN_RESET, false, PULL_NONE, 2);
	if (bus_pulled_up) {
		for (unsigned i = 0; i < 2; i++) {
			unsigned pin = i == 0 ? PIN_SDA : PIN_SCL;

			wr(GPIO_IO(pin), bus_original_io[i] & 2);
			wr(GPIO_CFG(pin), bus_original_cfg[i]);
			bus_found_cfg[i] = bus_original_cfg[i];
			bus_found_io[i] = bus_original_io[i];
		}
		bus_pulled_up = false;
	}
	if (WIRED->analog_supply != NULL) {
		supply_off(WIRED->analog_supply, &analog_supply_at);
	}
	/*
	 * (the I/O supply's vote is never withdrawn: a 1.8 V rail of RPMh's is others' as well, and a vote of this
	 * processor's for it is one with theirs -- the loader's, the firmware's: withdrawn, it switched the rail off
	 * under them and the phone hung, 15.12)
	 */
	for (unsigned i = 0; i < pins_kept; i++) {
		if (pin_number[i] != PIN_RESET) {
			wr(GPIO_IO(pin_number[i]), pin_found_io[i] & 2);
		}
		wr(GPIO_CFG(pin_number[i]), pin_found_cfg[i]);
	}
	__atomic_store_n(&powered, false, __ATOMIC_SEQ_CST);
	say("syna_tcm: powered off: in reset, what was switched on for it off again, the pins as found\n");
}

/* The reset held low and let go; the identify report the chip then sends by itself is read and said. */
static void
reset_pulse(void)
{
	uint8_t code = 0, marker = 0, pad = 0;
	unsigned length = 0;
	uint64_t until;

	gpio_set(PIN_RESET, false);
	wait_ms(RESET_LOW_MS);
	gpio_set(PIN_RESET, true);
	wait_ms(20);
	show_regs("after the reset");
	until = now_us() + RESET_WAIT_MS * 1000ull;
	while (now_us() < until && !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		if (!gpio_get(PIN_INT) && message_read(&code, message, &length, &marker, &pad) && marker == TCM_MARKER &&
		    code != TCM_STATUS_IDLE) {
			trace_message("after the reset", code, message, length, pad);
			if (code == TCM_REPORT_IDENTIFY) {
				take_identify(message, length);
				return;
			}
		}
		wait_ms(5);
	}
	say("syna_tcm: no identify report within %u ms of the reset (the interrupt line reads %s)\n", RESET_WAIT_MS + 20,
	    gpio_get(PIN_INT) ? "high" : "low");
}

enum bring_up { READY, NO_CHIP };

static enum bring_up
bring_up(void)
{
	show_pins();
	say("syna_tcm: step 2: the chip held in reset, its supplies switched on (I/O %s%s, analog %s%s)\n",
	    WIRED->io_supply != NULL ? WIRED->io_supply : "", HAS_IOVDD ? " by its pin" : "",
	    WIRED->analog_supply != NULL ? WIRED->analog_supply : "", HAS_AVDD ? " and its pin" : "");
	pins_record();
	gpio_output(PIN_RESET, false, PULL_NONE, 2);
	gpio_configure(PIN_INT, 0, PULL_UP, 2, false);
	wait_ms(1);
	if (WIRED->io_supply != NULL && !supply_on(WIRED->io_supply, IO_MILLIVOLTS, &io_supply_at)) {
		return NO_CHIP;
	}
	if (HAS_IOVDD) {
		gpio_output(PIN_IOVDD, true, PULL_NONE, 2);
		egpio_claim(PIN_IOVDD);
	}
	wait_ms(2);
	if (WIRED->analog_supply != NULL && !supply_on(WIRED->analog_supply, WIRED->analog_mv, &analog_supply_at)) {
		return NO_CHIP;
	}
	if (HAS_AVDD) {
		gpio_output(PIN_AVDD, true, PULL_NONE, 2);
		egpio_claim(PIN_AVDD);
	}
	wait_ms(SUPPLY_SETTLE_MS);
	bus_pull_up();
	wait_ms(1);
	say("syna_tcm: the I2C lines pulled up: gpio%u reads %u, gpio%u reads %u; the interrupt line %u; gpio%u (I/O "
	    "switch) reads %u\n", PIN_SDA, i2c_gpio_level(PIN_SDA), PIN_SCL, i2c_gpio_level(PIN_SCL), gpio_get(PIN_INT),
	    HAS_IOVDD ? PIN_IOVDD : 0, HAS_IOVDD ? gpio_get(PIN_IOVDD) : 0);
	show_regs("after power-up");
	say("syna_tcm: step 3: the reset let go after %u ms\n", RESET_LOW_MS);
	reset_pulse();
	say("syna_tcm: step 4: the chip asked who it is, at 0x%02x\n", ADDRESS);
	return identify() ? READY : NO_CHIP;
}

static void
look(void)
{
	unsigned length = 0;

	say("syna_tcm: touchscreen=-1: looking only\n");
	show_pins();
	(void)command(TCM_CMD_IDENTIFY, "identify", &length);
	say("syna_tcm: touchscreen=-1: nothing powered or configured\n");
}

/* ---- the thread ----------------------------------------------------------------------------------------------- */

static bool looking_only;

static bool
begin(void)
{
	__atomic_store_n(&busy, true, __ATOMIC_SEQ_CST);
	if (__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		__atomic_store_n(&busy, false, __ATOMIC_SEQ_CST);
		return false;
	}
	return true;
}

static void
done(void)
{
	__atomic_store_n(&busy, false, __ATOMIC_SEQ_CST);
}

static struct { unsigned failures, resets; uint64_t last_good_us; } trouble;

static bool
poll_once(unsigned tick)
{
	uint8_t code = 0, marker = 0, pad = 0;
	unsigned length = 0;
	bool pending = !gpio_get(PIN_INT), down = fingers_down() != 0, got;
	uint64_t now;

	if (!pending && tick % IDLE_LOOKS != 0) {
		if (down && now_us() - trouble.last_good_us >= LIFT_US * 4) {
			/* (a finger down and the chip silent for a second: the lift was missed) */
			release();
		}
		return true;
	}
	seen.looks++;
	got = message_read(&code, message, &length, &marker, &pad);
	now = now_us();
	if (!got || marker != TCM_MARKER) {
		seen.bad++;
		seen.reads_failed += !got;
		if (seen.bad <= 4) {
			say("syna_tcm: a read that is no message: %s (marker 0x%02x)\n", got ? "read" : failed, marker);
		}
		if (++trouble.failures >= TROUBLE_LOOKS) {
			release();
			say("syna_tcm: %u reads in a row without a message; resets so far %u of %u\n", trouble.failures, trouble.resets,
			    TROUBLE_RESETS);
			if (trouble.resets++ >= TROUBLE_RESETS) {
				return false;
			}
			reset_pulse();
			if (!identify()) {
				return false;
			}
			trouble.failures = 0;
		}
		return true;
	}
	trouble.failures = 0;
	if (code == TCM_STATUS_IDLE || code == TCM_STATUS_CONTINUED) {
		return true;
	}
	if (code != TCM_REPORT_TOUCH) {
		seen.other++;
		trace_message("a message", code, message, length, pad);
		if (code == TCM_REPORT_IDENTIFY) {
			/* (the chip reset itself: its configuration may differ now) */
			take_identify(message, length);
			release();
			(void)identify();
		}
		return true;
	}
	if (seen.reports < 16 || (traced < trace && down)) {
		trace_message("touch report", code, message, length, pad);
	}
	seen.reports++;
	trouble.last_good_us = now;
	if (report_config_length != 0) {
		struct syna_tcm_frame frame;

		if (syna_tcm_decode(report_config, report_config_length, message, length, panel_x, panel_y, &frame)) {
			report(&frame);
		} else if (seen.bad++ < 8) {
			trace_message("a touch report that does not fit its configuration", code, message, length, pad);
		}
	}
	if (tick % (60 * 1000 / POLL_MS) == 0) {
		say("syna_tcm: so far %u touch reports and %u other messages in %u reads (%u bad, %u failed), %u finger positions\n",
		    seen.reports, seen.other, seen.looks, seen.bad, seen.reads_failed, seen.positions);
	}
	return true;
}

static void
syna_thread(__unused void *parameter, __unused wait_result_t result)
{
	bool supplied = WIRED->io_supply != NULL || WIRED->analog_supply != NULL;

	tlmm = ml_io_map(TLMM_PHYS, TLMM_SIZE);
	if (tlmm == 0) {
		say("syna_tcm: the pins could not be mapped\n");
		thread_terminate(current_thread());
		return;
	}
	if (looking_only) {
		if (begin()) {
			look();
			done();
		}
		thread_terminate(current_thread());
		return;
	}
	if (supplied) {
		rsc = ml_io_map(RSC_PHYS, RSC_SIZE);
		cmd_db = ml_io_map_wcomb(CMD_DB_PHYS, CMD_DB_SIZE);
	}
	if (!begin()) {
		thread_terminate(current_thread());
		return;
	}
	if ((supplied && (rsc == 0 || cmd_db == 0)) || bring_up() != READY) {
		say("syna_tcm: touch screen unavailable\n");
		power_off();
		done();
		thread_terminate(current_thread());
		return;
	}
	done();
	say("syna_tcm: step 5: touch screen ready, %u x %u; the interrupt line (gpio%u) is looked at every %u ms\n", panel_x,
	    panel_y, PIN_INT, POLL_MS);
	trouble.last_good_us = now_us();
	for (unsigned tick = 1; begin(); tick++) {
		if (!poll_once(tick)) {
			release();
			say("syna_tcm: stopped: the chip does not come back\n");
			power_off();
			done();
			break;
		}
		done();
		wait_ms(POLL_MS);
	}
	thread_terminate(current_thread());
}

void
hakios_syna_tcm_init(void)
{
	const struct hakios_board *b = hakios_board();
	int32_t enabled = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("touchscreen", &enabled, sizeof(enabled)) || !enabled) {
		return;
	}
	looking_only = enabled == -1;
	if (b == NULL || b->pins.tlmm == 0) {
		say("syna_tcm: disabled: the SoC file does not say where the pins are (pins { })\n");
		return;
	}
	if (WIRED->sda == WIRED->scl || WIRED->address == 0 || WIRED->interrupt == WIRED->reset) {
		say("syna_tcm: disabled: the board file does not say how the controller is wired (touch-i2c { })\n");
		return;
	}
	if ((WIRED->io_supply != NULL || WIRED->analog_supply != NULL) && (b->rpmh.cmd_db == 0 || b->rpmh.rsc == 0)) {
		say("syna_tcm: disabled: touch-i2c { } names a supply, and the SoC file does not say where RPMh is (rpmh { })\n");
		return;
	}
	panel_x = WIRED->max_x;
	panel_y = WIRED->max_y;
	if (panel_x == 0 || panel_y == 0) {
		say("syna_tcm: disabled: touch-i2c { } has no coordinates\n");
		return;
	}
	i2c_bus.sda = PIN_SDA;
	i2c_bus.scl = PIN_SCL;
	PE_parse_boot_argn("touch_flip", &flip, sizeof(flip));
	PE_parse_boot_argn("syna_trace", &trace, sizeof(trace));
	__atomic_store_n(&started, true, __ATOMIC_SEQ_CST);
	if (kernel_thread_start(syna_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		__atomic_store_n(&started, false, __ATOMIC_SEQ_CST);
		say("syna_tcm: cannot start the touch screen's thread\n");
	}
}

/* At the run's end and on a panic's way out (as hakios_ft5x06_quiesce()). */
void
hakios_syna_tcm_quiesce(void)
{
	unsigned clocks = 0;

	if (!__atomic_load_n(&started, __ATOMIC_SEQ_CST)) {
		return;
	}
	__atomic_store_n(&leaving, true, __ATOMIC_SEQ_CST);
	for (unsigned i = 0; i < 100 && __atomic_load_n(&busy, __ATOMIC_SEQ_CST); i++) {
		spin_us(1000);
	}
	if (tlmm == 0) {
		return;
	}
	if (__atomic_load_n(&on_bus, __ATOMIC_SEQ_CST)) {
		i2c_gpio_stop(&i2c_bus);
		bus_give_back();
		if (!i2c_gpio_level(PIN_SDA) || !i2c_gpio_level(PIN_SCL)) {
			bool came_back = i2c_gpio_unwedge(&i2c_bus, &clocks);

			bus_give_back();
			say("syna_tcm: at the run's end: a transfer cut off: %s\n", came_back ? "the bus came back" : "THE BUS IS NOT AT REST");
		}
	}
	if (__atomic_load_n(&powered, __ATOMIC_SEQ_CST)) {
		say("syna_tcm: at the run's end: %u touch reports in %u reads, %u finger positions\n", seen.reports, seen.looks,
		    seen.positions);
	}
	power_off();
}
