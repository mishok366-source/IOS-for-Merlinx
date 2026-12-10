/*
 * The touch screen of the Xiaomi Redmi Note 9 (merlin / merlinx, MT6768 Helio G85):
 * a FocalTech FT8719 on SPI0 of the MT6768, as a source of touches for
 * /dev/redwood-touch (sys/redwood_input.h). Activated with boot-arg touchscreen=4.
 *
 * On this phone the touch controller answers to the device tree node the vendor wrote
 * for a Novatek part (spi0@1100a000/novatek@0, whose compatible list also says
 * "focaltech,fts"), and the chip fitted is a FocalTech FT8719: the Linux driver of the
 * phone (FT8719P, "Focaltech V3.1 20190807") reports IC 0x8719 on it, and the panel's
 * command line says LCM_name=ft8719_fhdp_dsi_vdo_xinli_lcm_drv. So the Novatek driver
 * (redwood_nvt.c, touchscreen=3) can never work here; this one speaks FocalTech's SPI.
 *
 * Hardware configuration (from merlin.dts & pinctrl-mtk-mt6768.h):
 *   SPI controller: SPI0 at 0x1100a000 (the pins are driven by hand, as in redwood_nvt.c)
 *   Pins:
 *     GPIO 1:   IRQ line (bank 0 bit 1, active low, pull-up, IOCFG_RM base 5)
 *     GPIO 92:  RST line (bank 2 bit 28, active low, idle high, IOCFG_RM base 5)
 *     GPIO 32:  MI  (bank 1 bit 0, mode 0: GPIO input, IES enabled)
 *     GPIO 33:  CS  (bank 1 bit 1, mode 0: GPIO output, idle high)
 *     GPIO 34:  MO  (bank 1 bit 2, mode 0: GPIO output, idle low)
 *     GPIO 35:  CLK (bank 1 bit 3, mode 0: GPIO output, idle low)
 *   Resolution: 1080 x 2340
 *   Max touches: 10
 *
 * The protocol is the application mode one of the vendor's FT8719P driver
 * (focaltech_spi.c, focaltech_core.c, focaltech_common.h): SPI mode 1, chip select low
 * for a whole packet, a pause of 30 us after the packet's first byte and of 150 us after
 * the packet with chip select high.
 *
 *   status query:  TX 05 00 00 00 00                     RX ...... SS
 *                  (SS: bit 0 set and bit 7 clear = firmware running and bus idle)
 *   command:       TX C0 00 00 00 CC CMD... LENH LENL     (CC = control | command length)
 *   write data:    TX 3F 00 00 00 DATA...
 *   read data:     TX 3F 00 00 00 00...                   RX .... DATA... CRC16
 *                  (CRC-16/KERMIT, little endian, over the data only; read control is
 *                  0xA0, write control 0x00)
 *
 * A touch report is read with a bare data packet; its buffer is a snapshot of the panel:
 *   [0] 0x9? (report), [1] number of points, then six bytes per point:
 *   [0] event << 6 | X high nibble, [1] X low, [2] id << 4 | Y high nibble,
 *   [3] Y low, [4] pressure, [5] area << 4
 * An idle panel answers 0x90, count 0 (and a stale "up" record for the last finger), and
 * some firmware answers all 0xff while idle; both mean "no finger down".
 *
 * The chip keeps its application firmware in its own flash (the recovery kernel reports
 * "tp is in fw mode", IC 0x8719), so nothing is downloaded here: a reset restarts it in
 * application mode, and it scans and reports on its own. It does answer register reads
 * only while awake (a sleeping chip, after the screen was blanked, returns bad CRCs), so
 * the reset at the start is what makes the initial probe work.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/redwood_input.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void redwood_tl(const char *format, ...) __printflike(1, 2);

#define GPIO_PHYS       0x10005000
#define GPIO_SIZE       0x1000

#define IOCFG_RM_PHYS   0x10002800
#define IOCFG_RM_SIZE   0x1000

#define PANEL_W         1080
#define PANEL_H         2340
#define MAX_FINGERS     10

/*
 * A report: 0x9?, count, then six bytes per point -- 62 bytes. The chip's data packet
 * carries the report followed by its 28-byte gesture buffer, and its CRC covers both:
 * the vendor driver reads FTS_TOUCH_DATA_LEN (63) - 1 + FTS_GESTURE_DATA_LEN (28) = 90
 * bytes at every interrupt. Reading only the report makes every CRC check fail.
 */
#define TOUCH_BYTES     (2 + 6 * MAX_FINGERS)
#define GESTURE_BYTES   28
#define REPORT_BYTES    (TOUCH_BYTES + GESTURE_BYTES)
#define MAX_PACKET      (4 + REPORT_BYTES + 2)

static vm_offset_t gpio;
static vm_offset_t iocfg;

#define rd(base, off)           (*(volatile uint32_t *)((base) + (off)))
#define wr(base, off, val)      (*(volatile uint32_t *)((base) + (off)) = (val))

#define GPIO_DIR0_SET   0x004
#define GPIO_DIR0_CLR   0x008
#define GPIO_DIR1_SET   0x014
#define GPIO_DIR1_CLR   0x018
#define GPIO_DIR2_SET   0x024
#define GPIO_DIR2_CLR   0x028

#define GPIO_DOUT1_SET  0x114
#define GPIO_DOUT1_CLR  0x118
#define GPIO_DOUT2_SET  0x124
#define GPIO_DOUT2_CLR  0x128

#define GPIO_DIN0       0x200
#define GPIO_DIN1       0x210

#define BANK0_IRQ       (1u << 1)
#define BANK2_RST       (1u << 28)
#define BANK1_MI        (1u << 0)
#define BANK1_CS        (1u << 1)
#define BANK1_MO        (1u << 2)
#define BANK1_CLK       (1u << 3)

static inline void
clk_set(bool high)
{
	wr(gpio, high ? GPIO_DOUT1_SET : GPIO_DOUT1_CLR, BANK1_CLK);
}

static inline void
cs_set(bool high)
{
	wr(gpio, high ? GPIO_DOUT1_SET : GPIO_DOUT1_CLR, BANK1_CS);
}

static inline void
mo_set(bool high)
{
	wr(gpio, high ? GPIO_DOUT1_SET : GPIO_DOUT1_CLR, BANK1_MO);
}

static inline void
rst_set(bool high)
{
	wr(gpio, high ? GPIO_DOUT2_SET : GPIO_DOUT2_CLR, BANK2_RST);
}

static inline bool
mi_get(void)
{
	return (rd(gpio, GPIO_DIN1) & BANK1_MI) != 0;
}

static inline bool
irq_get(void)
{
	return (rd(gpio, GPIO_DIN0) & BANK0_IRQ) != 0;
}

static inline void
pin_settle(void)
{
	(void)rd(gpio, GPIO_DIN1);
}

static void
set_pin_mode(unsigned pin, unsigned mode)
{
	unsigned reg_idx = pin / 8;
	unsigned bit_pos = (pin % 8) * 4;
	uint32_t mask = 0x7u << bit_pos;
	uint32_t val = (mode & 0x7u) << bit_pos;

	uint32_t clr_off = 0x308 + reg_idx * 0x10;
	uint32_t set_off = 0x304 + reg_idx * 0x10;

	wr(gpio, clr_off, mask);
	if (val) {
		wr(gpio, set_off, val);
	}
}

/*
 * SPI mode 1 (CPOL=0, CPHA=1) by hand: the interface the vendor's driver sets
 * (focaltech_core.c: spi->mode = SPI_MODE_1). Data changes on the rising edge and is
 * sampled on the falling one, so each bit is: drive MOSI, raise CLK, lower CLK, read MI.
 */
static void
fts_transfer(const uint8_t *tx, uint8_t *rx, uint32_t len)
{
	cs_set(false);
	pin_settle();
	pin_settle();

	for (uint32_t at = 0; at < len; at++) {
		uint8_t out = tx ? tx[at] : 0;
		uint8_t in = 0;

		for (int bit = 7; bit >= 0; bit--) {
			mo_set((out >> bit) & 1);
			pin_settle();

			clk_set(true);
			pin_settle();

			clk_set(false);
			pin_settle();

			if (mi_get()) {
				in |= (1u << bit);
			}
			pin_settle();
		}
		if (rx) {
			rx[at] = in;
		}
		if (at == 0) {
			/* the vendor's fts_spi_transfer: the first byte, then 30 us, then the rest */
			delay(30);
		}
	}
	cs_set(true);
	pin_settle();
	pin_settle();
	delay(150);     /* chip select must stay high at least 150 us between packets */
}

static uint16_t
fts_crc16(const uint8_t *data, uint32_t len)
{
	uint16_t crc = 0xFFFF;

	for (uint32_t i = 0; i < len; i++) {
		crc ^= data[i];
		for (unsigned bit = 0; bit < 8; bit++) {
			crc = (crc & 1) ? (uint16_t)((crc >> 1) ^ 0x8408) : (uint16_t)(crc >> 1);
		}
	}
	return crc;
}

/* The bus is idle when the status byte has bit 0 set and bit 7 clear. */
static bool
fts_wait_idle(unsigned tries)
{
	uint8_t tx[5] = { 0x05, 0, 0, 0, 0 };
	uint8_t rx[5];
	int status = -1;

	for (unsigned i = 0; i < tries; i++) {
		memset(rx, 0, sizeof(rx));
		fts_transfer(tx, rx, sizeof(tx));
		status = rx[4];
		if ((status & 0x81) == 0x01) {
			return true;
		}
		delay(100);
	}

	if (status >= 0 && status != 0xff) {
		redwood_tl("fts: bus not idle (status 0x%02x)\n", status);
	}
	return false;
}

static void
fts_command(uint8_t control, const uint8_t *cmd, uint32_t len)
{
	uint8_t tx[4 + 1 + 8];

	memset(tx, 0, sizeof(tx));
	tx[0] = 0xC0;
	tx[4] = control | (len & 0x0F);
	memcpy(&tx[5], cmd, len);
	fts_transfer(tx, NULL, 5 + len);
}

static bool
fts_read_regs(uint8_t reg, uint8_t *out, uint32_t len)
{
	uint8_t cmd[3];
	uint8_t tx[MAX_PACKET];
	uint8_t rx[MAX_PACKET];

	if (len == 0 || len > REPORT_BYTES) {
		return false;
	}
	cmd[0] = reg;
	cmd[1] = (len >> 8) & 0xFF;
	cmd[2] = len & 0xFF;

	for (unsigned attempt = 0; attempt < 3; attempt++) {
		if (!fts_wait_idle(100)) {
			continue;
		}
		fts_command(0xA0, cmd, sizeof(cmd));
		if (!fts_wait_idle(100)) {
			continue;
		}

		memset(tx, 0, sizeof(tx));
		memset(rx, 0, sizeof(rx));
		tx[0] = 0x3F;
		fts_transfer(tx, rx, 4 + len + 2);

		uint16_t crc = (uint16_t)rx[4 + len] | ((uint16_t)rx[4 + len + 1] << 8);
		if (fts_crc16(&rx[4], len) == crc) {
			memcpy(out, &rx[4], len);
			return true;
		}
	}
	return false;
}

static bool
fts_read_reg(uint8_t reg, uint8_t *value)
{
	return fts_read_regs(reg, value, 1);
}

static bool
fts_write_reg(uint8_t reg, uint8_t value)
{
	uint8_t cmd[3] = { reg, 0x00, 0x01 };
	uint8_t tx[5] = { 0x3F, 0, 0, 0, 0 };

	if (!fts_wait_idle(100)) {
		return false;
	}
	fts_command(0x00, cmd, sizeof(cmd));
	if (!fts_wait_idle(100)) {
		return false;
	}
	tx[4] = value;
	fts_transfer(tx, NULL, sizeof(tx));
	return true;
}

/* A bare data packet is the panel's current report; no command and no status wait. */
static uint8_t last_rx[8];
static bool first_report_logged;

static bool
fts_read_report(uint8_t *report)
{
	uint8_t tx[MAX_PACKET];
	uint8_t rx[MAX_PACKET];

	memset(tx, 0, sizeof(tx));
	memset(rx, 0, sizeof(rx));
	tx[0] = 0x3F;
	fts_transfer(tx, rx, 4 + REPORT_BYTES + 2);
	memcpy(last_rx, &rx[4], sizeof(last_rx));

	uint16_t crc = (uint16_t)rx[4 + REPORT_BYTES] |
	    ((uint16_t)rx[4 + REPORT_BYTES + 1] << 8);
	if (fts_crc16(&rx[4], REPORT_BYTES) != crc) {
		return false;
	}
	if (!first_report_logged) {
		first_report_logged = true;
		redwood_tl("fts: first report %02x %02x %02x %02x %02x %02x %02x %02x\n",
		    rx[4], rx[5], rx[6], rx[7], rx[8], rx[9], rx[10], rx[11]);
	}
	memcpy(report, &rx[4], REPORT_BYTES);
	return true;
}

static bool down[MAX_FINGERS];
static uint32_t last_x[MAX_FINGERS], last_y[MAX_FINGERS];
static unsigned touch_events;

static void
fts_release_all(void)
{
	for (unsigned id = 0; id < MAX_FINGERS; id++) {
		if (down[id]) {
			redwood_touch_post(REDWOOD_TOUCH_UP, id,
			    last_x[id] * 65535 / (PANEL_W - 1),
			    last_y[id] * 65535 / (PANEL_H - 1));
			down[id] = false;
			touch_events++;
		}
	}
}

/*
 * Decode one report and post what changed. The frame is a snapshot, so a finger that is
 * not in it is one that lifted. Unusable frames change nothing (the next read is soon),
 * except an all-0xff idle frame, which is the chip saying "nothing on the panel".
 */
static void
fts_frame(const uint8_t *report, uint32_t log)
{
	bool seen[MAX_FINGERS] = { false };
	uint32_t xs[MAX_FINGERS] = { 0 }, ys[MAX_FINGERS] = { 0 };
	unsigned active = 0;
	uint8_t count;
	bool all_ff = true;

	for (unsigned i = 0; i < TOUCH_BYTES; i++) {
		if (report[i] != 0xFF) {
			all_ff = false;
			break;
		}
	}
	if (all_ff) {
		fts_release_all();
		return;
	}
	if ((report[0] & 0xF0) != 0x90) {
		return;         /* not a report: leave the fingers as they are */
	}
	count = report[1] & 0x0F;
	if (count == 0) {
		fts_release_all();
		return;
	}
	if (count > MAX_FINGERS) {
		return;
	}

	for (unsigned i = 0; i < MAX_FINGERS; i++) {
		const uint8_t *point = &report[2 + 6 * i];
		uint32_t id = point[2] >> 4;
		uint32_t event = point[0] >> 6;

		if (id >= MAX_FINGERS) {
			break;          /* unused slots carry 0xff */
		}
		if (event == 1) {
			continue;       /* an explicit lift */
		}
		if (event >= 3) {
			continue;
		}

		uint32_t x = ((uint32_t)(point[0] & 0x0F) << 8) | point[1];
		uint32_t y = ((uint32_t)(point[2] & 0x0F) << 8) | point[3];

		if (x >= PANEL_W || y >= PANEL_H) {
			continue;
		}
		seen[id] = true;
		xs[id] = x;
		ys[id] = y;
		active++;
	}

	if (active == 0) {
		fts_release_all();
		return;
	}

	for (unsigned id = 0; id < MAX_FINGERS; id++) {
		if (seen[id]) {
			uint32_t nx = xs[id] * 65535 / (PANEL_W - 1);
			uint32_t ny = ys[id] * 65535 / (PANEL_H - 1);

			if (!down[id]) {
				redwood_touch_post(REDWOOD_TOUCH_DOWN, id, nx, ny);
				if (log >= 2) {
					printf("fts: finger %u down at (%u, %u)\n", id, xs[id], ys[id]);
				}
				touch_events++;
			} else if (xs[id] != last_x[id] || ys[id] != last_y[id]) {
				redwood_touch_post(REDWOOD_TOUCH_MOVE, id, nx, ny);
			}
			last_x[id] = xs[id];
			last_y[id] = ys[id];
			down[id] = true;
		} else if (down[id]) {
			redwood_touch_post(REDWOOD_TOUCH_UP, id,
			    last_x[id] * 65535 / (PANEL_W - 1),
			    last_y[id] * 65535 / (PANEL_H - 1));
			down[id] = false;
			touch_events++;
			if (log >= 2) {
				printf("fts: finger %u lifted at (%u, %u)\n", id, last_x[id], last_y[id]);
			}
		}
	}
}

static void
fts_reset(void)
{
	rst_set(false);
	delay(20000);
	rst_set(true);
	delay(200000);
}

static bool
fts_probe(void)
{
	uint8_t idh = 0, idl = 0, version = 0, power = 0, work = 0;

	for (unsigned attempt = 0; attempt < 15; attempt++) {
		if (!fts_read_reg(0xA3, &idh) || !fts_read_reg(0x9F, &idl)) {
			delay(100000);
			continue;
		}
		if ((idh != 0x87) || (idl != 0x19)) {
			redwood_tl("fts: chip id 0x%02x%02x is not an FT8719 (0x8719)\n", idh, idl);
			delay(100000);
			continue;
		}
		fts_read_reg(0xA6, &version);
		/* 0x03 is the chip's sleep value (FTS_REG_POWER_MODE_SLEEP); a reset should clear it. */
		if (fts_read_reg(0xA5, &power) && power == 0x03) {
			printf("fts: power mode 0x03 (asleep), asking for active\n");
			fts_write_reg(0xA5, 0x00);
			power = 0x00;
		}
		if (fts_read_reg(0x00, &work) && (work & 0x70) != 0) {
			printf("fts: work mode 0x%02x, asking for normal (0x00)\n", work);
			fts_write_reg(0x00, 0x00);
			work = 0x00;
		}
		printf("fts: FocalTech FT8719 on SPI0, IC 0x%02x%02x, firmware 0x%02x, power 0x%02x, work 0x%02x\n",
		    idh, idl, version, power, work);
		redwood_tl("fts: FT8719 ready, IC 0x%02x%02x firmware 0x%02x power 0x%02x work 0x%02x\n",
		    idh, idl, version, power, work);
		return true;
	}

	redwood_tl("fts: no FT8719 application ID after reset (last 0x%02x%02x)\n", idh, idl);
	return false;
}

static void
fts_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint32_t poll_us = 4000, log = 0;
	uint8_t report[REPORT_BYTES];
	uint32_t bad = 0, resets = 0;
	unsigned irq_logged = 0;
	bool ready = false;

	PE_parse_boot_argn("touch_poll_us", &poll_us, sizeof(poll_us));
	PE_parse_boot_argn("touchlog", &log, sizeof(log));
	if (poll_us < 500 || poll_us > 100000) {
		poll_us = 4000;
	}

	gpio = ml_io_map(GPIO_PHYS, GPIO_SIZE);
	iocfg = ml_io_map(IOCFG_RM_PHYS, IOCFG_RM_SIZE);
	if (!gpio || !iocfg) {
		printf("fts: ml_io_map failed for GPIO or IOCFG!\n");
		return;
	}

	/* Input enable and pull settings, as redwood_nvt.c found them for this panel. */
	wr(iocfg, 0x064, (1u << 8) | (1u << 20) | (1u << 29) | (1u << 30) | (1u << 31));
	wr(iocfg, 0x074, 1u << 0);
	wr(iocfg, 0x088, 1u << 8);      /* no pull-down on GPIO 1 */
	wr(iocfg, 0x0a4, 1u << 8);      /* pull-up on GPIO 1 */
	wr(iocfg, 0x104, (1u << 5) | (1u << 18));
	__asm__ volatile ("dsb sy");

	set_pin_mode(1, 0);             /* GPIO 1: IRQ */
	set_pin_mode(92, 0);            /* GPIO 92: RST */
	set_pin_mode(32, 0);            /* GPIO 32: MI */
	set_pin_mode(33, 0);            /* GPIO 33: CS */
	set_pin_mode(34, 0);            /* GPIO 34: MO */
	set_pin_mode(35, 0);            /* GPIO 35: CLK */

	wr(gpio, GPIO_DIR2_SET, BANK2_RST);
	wr(gpio, GPIO_DOUT2_SET, BANK2_RST);
	wr(gpio, GPIO_DIR0_CLR, BANK0_IRQ);
	wr(gpio, GPIO_DIR1_SET, BANK1_CS | BANK1_MO | BANK1_CLK);
	wr(gpio, GPIO_DIR1_CLR, BANK1_MI);
	wr(gpio, GPIO_DOUT1_SET, BANK1_CS);
	wr(gpio, GPIO_DOUT1_CLR, BANK1_CLK | BANK1_MO);
	__asm__ volatile ("dsb sy");

	fts_reset();
	ready = fts_probe();

	printf("fts: FocalTech FT8719 thread running (poll %u us, IRQ initial %u)\n", poll_us, irq_get());

	for (uint32_t tick = 1;; tick++) {
		bool any_down = false, assert = !irq_get();

		for (unsigned id = 0; id < MAX_FINGERS; id++) {
			if (down[id]) {
				any_down = true;
				break;
			}
		}

		if (assert && irq_logged < 8) {
			irq_logged++;
			printf("fts: IRQ low (report waiting), tick %u\n", tick);
		}

		/*
		 * Read on every pass: the data packet is a snapshot, so a repeated read costs
		 * nothing but a few hundred microseconds, while a pulse on the IRQ line that a
		 * poll in between missed would lose the touch.
		 */
		if (fts_read_report(report)) {
			bad = 0;
			fts_frame(report, log);

			/*
			 * A sleeping chip (the screen was blanked in Android) answers with bad
			 * CRCs. A reset brings it back; never interrupt a finger that is down.
			 */
		} else if (++bad >= 25 && !any_down && resets < 8) {
			printf("fts: %u bad reads, resetting the controller\n", bad);
			redwood_tl("fts: %u bad reads (last %02x %02x %02x %02x %02x %02x %02x %02x), resetting\n",
			    bad, last_rx[0], last_rx[1], last_rx[2], last_rx[3],
			    last_rx[4], last_rx[5], last_rx[6], last_rx[7]);
			fts_release_all();
			fts_reset();
			ready = fts_probe();
			resets++;
			bad = 0;
		}

		if (tick % 5000 == 0 && log) {
			printf("fts: tick %u, ready %u, IRQ %u, events %u, resets %u\n",
			    tick, ready, irq_get(), touch_events, resets);
		}

		delay(poll_us);
	}
}

void
redwood_fts_init(void)
{
	uint32_t which = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("touchscreen", &which, sizeof(which)) || which != 4) {
		return;
	}
	if (kernel_thread_start(fts_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		printf("fts: cannot start the FocalTech touch screen thread\n");
	}
}
