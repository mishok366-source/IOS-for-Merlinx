/*
 * The touch screen of the Xiaomi Redmi Note 9 (merlin / merlinx, MT6768 Helio G85):
 * a FocalTech FT8719 on SPI0 of the MT6768, as a source of touches for
 * /dev/redwood-touch (sys/redwood_input.h). Activated with boot-arg touchscreen=4.
 *
 * On this phone the touch controller answers to the device tree node the vendor wrote
 * for a Novatek part (spi0@1100a000/novatek@0, whose compatible list also says
 * "focaltech,fts"), and the chip fitted is a FocalTech FT8719: the recovery kernel's
 * FTS driver probes it as "IC 0x8719", and the panel's command line says
 * LCM_name=ft8719_fhdp_dsi_vdo_xinli_lcm_drv.
 *
 * The chip has no application of its own to run after a reset: it comes up in its ROM
 * (the vendor calls it "boot mode") and waits for the application image to be written
 * into its PRAM. The Android driver therefore downloads focaltech_ts_fw_xinli.bin on
 * every boot (FTS_AUTO_UPGRADE_EN in focaltech_flash.c) -- the recovery kernel's log
 * shows it: "enter into boot environment", 61,732 bytes written, ECC checked, "pram
 * start". Without that download the chip never scans, and it never reports a touch.
 *
 * So this driver does the same before it reads reports: reset, enter boot (0x55 / 0xAA),
 * read the boot ID (0x90), write the application to PRAM (0xAE packets), check ECC
 * (0xCC/0xCE/0xCD), start it (0x08), then switch to the application's command framing.
 * The two modes differ in two places, both from focaltech_spi.c:
 *   - the busy status byte: bit 0 set and bit 7 clear when the application runs (0x01),
 *     both clear while the ROM is in charge (0x00);
 *   - command packets: in application mode a command carries the data length in two
 *     trailing bytes, in boot mode it does not (the flash commands carry their own).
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
 * The SPI wire protocol is the vendor's (focaltech_spi.c): mode 1, chip select low for
 * a whole packet, a pause of 30 us after the packet's first byte and of 150 us after
 * the packet with chip select high. The vendor's controller runs at 6 MHz; hand-driven
 * it is slower, which the chip accepts.
 *
 *   status query:  TX 05 00 00 00 00                     RX ...... SS
 *   command:       TX C0 00 00 00 CC CMD... [LENH LENL]  (CC = control | command length)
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
 * The application image is redwood_fts_fw.h, generated from the phone's own
 * focaltech_ts_fw_xinli.bin (the first 61,732 bytes, the length its header names).
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/redwood_input.h>
#include <sys/systm.h>

#include "redwood_fts_fw.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void redwood_tl(const char *format, ...) __printflike(1, 2);
extern int redwood_vldo28_enable(void);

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

/* The vendor's flash protocol: focaltech_flash.c and focaltech_flash.h. */
#define FTS_BOOT_ID_H       0x87
#define FTS_BOOT_ID_L       0x19
#define FTS_CMD_START1      0x55
#define FTS_CMD_START2      0xAA
#define FTS_CMD_READ_ID     0x90
#define FTS_ROMBOOT_WRITE   0xAE            /* 0xAE addr[3] len[2] + data */
#define FTS_ROMBOOT_ECC     0xCC            /* 0xCC addr[3] len[3] */
#define FTS_ROMBOOT_ECC_FIN 0xCE            /* poll one byte until 0x00 */
#define FTS_ROMBOOT_ECC_GET 0xCD            /* two bytes, big endian */
#define FTS_ROMBOOT_APP     0x08            /* remap PRAM and run it */
#define FTS_FLASH_PACKET    (32 * 1024 - 16) /* the vendor's fast-download packet */
#define FTS_SLOW_PACKET     (4 * 1024 - 4)   /* without fast download */

#define FTS_REG_CHIP_ID     0xA3
#define FTS_REG_CHIP_ID2    0x9F
#define FTS_REG_POWER_MODE  0xA5
#define FTS_REG_FW_VER      0xA6
#define FTS_REG_WORKMODE    0x00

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
static inline uint8_t
fts_bits(uint8_t out)
{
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
	return in;
}

/*
 * One packet on the wire: the first byte of the buffer, then -- 30 us later, chip select
 * still low -- the rest *from offset four*. That is what the vendor's fts_spi_transfer
 * does: it queues one one-byte transfer and then a second starting at tx_buf[4], so bytes
 * 1..3 of its buffers never reach the chip. The three are padding: the packet the chip
 * takes is one command byte (0xC0 command, 0x3F data, 0x05 status) followed at once by its
 * payload, and the reply lands in the same place it was read from -- rx[4] and on. Sending
 * the padding as well, as this did, puts three zero bytes between the command and its
 * payload, and every packet the chip sees is then an empty command.
 */
static void
fts_transfer(const uint8_t *tx, uint8_t *rx, uint32_t len)
{
	uint8_t in;

	cs_set(false);
	pin_settle();
	pin_settle();

	if (len == 0) {
		cs_set(true);
		return;
	}
	in = fts_bits(tx ? tx[0] : 0);
	if (rx) {
		rx[0] = in;
	}
	delay(30);      /* the vendor's DELAY_AFTER_FIRST_BYTE */

	for (uint32_t at = 4; at < len; at++) {
		in = fts_bits(tx ? tx[at] : 0);
		if (rx) {
			rx[at] = in;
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

static uint16_t
fts_ecc16(const uint8_t *data, uint32_t len)
{
	uint16_t ecc = 0;

	for (uint32_t i = 0; i + 1 < len; i += 2) {
		ecc ^= ((uint16_t)data[i] << 8) | data[i + 1];
		for (unsigned bit = 0; bit < 16; bit++) {
			ecc = (ecc & 1) ? (uint16_t)((ecc >> 1) ^ 0x8408) : (uint16_t)(ecc >> 1);
		}
	}
	return ecc;
}

/*
 * The chip is in its ROM until the application is started: the two modes answer the
 * status query differently. In application mode the byte is 0x01 (bit 0 set, bit 7
 * clear), in boot mode 0x00 (both clear), as focaltech_spi.c's fts_wait_idle says.
 */
static bool fts_boot_mode = true;

static bool
fts_wait_idle(unsigned tries)
{
	uint8_t tx[5] = { 0x05, 0, 0, 0, 0 };
	uint8_t rx[5];
	uint8_t want = fts_boot_mode ? 0x00 : 0x01;
	int status = -1;

	for (unsigned i = 0; i < tries; i++) {
		memset(rx, 0, sizeof(rx));
		fts_transfer(tx, rx, sizeof(tx));
		status = rx[4];
		if ((status & 0x81) == want) {
			return true;
		}
		delay(100);
	}

	if (status >= 0 && status != 0xff) {
		redwood_tl("fts: bus not idle (status 0x%02x, %s mode)\n",
		    status, fts_boot_mode ? "boot" : "application");
	}
	return false;
}

static void
fts_send_cmd(uint8_t control, const uint8_t *cmd, uint32_t len)
{
	uint8_t tx[4 + 1 + 16];

	if (len > sizeof(tx) - 5) {
		return;
	}
	memset(tx, 0, sizeof(tx));
	tx[0] = 0xC0;
	tx[4] = control | (len & 0x0F);
	memcpy(&tx[5], cmd, len);
	fts_transfer(tx, NULL, 5 + len);
}

/*
 * A command read. In application mode the command must carry the length of the data it
 * asks for, in two bytes after the command itself; in boot mode it must not.
 */
static bool
fts_read_cmd(const uint8_t *cmd, uint32_t cmdlen, uint8_t *out, uint32_t len)
{
	uint8_t c[16];
	uint8_t tx[MAX_PACKET];
	uint8_t rx[MAX_PACKET];
	uint32_t clen;

	if (len == 0 || len > REPORT_BYTES || cmdlen > 13) {
		return false;
	}
	memcpy(c, cmd, cmdlen);
	clen = cmdlen;
	if (!fts_boot_mode) {
		c[clen++] = (len >> 8) & 0xFF;
		c[clen++] = len & 0xFF;
	}

	for (unsigned attempt = 0; attempt < 3; attempt++) {
		if (!fts_wait_idle(100)) {
			continue;
		}
		fts_send_cmd(0xA0, c, clen);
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

/*
 * A command write, with or without data. In application mode a command that carries
 * data has the data's length in two bytes after the command; the boot protocol's flash
 * commands carry the length themselves and must not get it twice. A command without
 * data (0x55, 0x08) has no length bytes in either mode.
 */
static uint8_t fts_txbuf[4 + FTS_FLASH_PACKET];

static bool
fts_write_cmd(const uint8_t *cmd, uint32_t cmdlen, const uint8_t *data, uint32_t datalen)
{
	uint8_t c[16];
	uint32_t clen;

	if (cmdlen > 13 || datalen > sizeof(fts_txbuf) - 4) {
		return false;
	}
	memcpy(c, cmd, cmdlen);
	clen = cmdlen;
	if (!fts_boot_mode && data && datalen) {
		c[clen++] = (datalen >> 8) & 0xFF;
		c[clen++] = datalen & 0xFF;
	}

	if (!fts_wait_idle(100)) {
		return false;
	}
	fts_send_cmd(0x00, c, clen);

	if (data && datalen) {
		if (!fts_wait_idle(100)) {
			return false;
		}
		memset(fts_txbuf, 0, 4);
		fts_txbuf[0] = 0x3F;
		memcpy(&fts_txbuf[4], data, datalen);
		fts_transfer(fts_txbuf, NULL, 4 + datalen);
	}
	return true;
}

static bool
fts_read_reg(uint8_t reg, uint8_t *value)
{
	uint8_t cmd = reg;

	return fts_read_cmd(&cmd, 1, value, 1);
}

static bool
fts_write_reg(uint8_t reg, uint8_t value)
{
	uint8_t cmd = reg;

	return fts_write_cmd(&cmd, 1, &value, 1);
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

/*
 * The vendor's reset (focaltech_core.c, fts_reset_proc): the line low for a
 * millisecond, then high. The caller leaves the chip the time its mode needs.
 */
static void
fts_hw_reset(void)
{
	rst_set(false);
	delay(1000);
	rst_set(true);
}

/*
 * After a reset the chip is in its ROM. The vendor enters it with 0x55 (some paths add
 * 0xAA), waits, then reads the boot ID with command 0x90. Try both start forms and a
 * few times: the ROM can be slow to answer right after power-up.
 */
static bool
fts_enter_boot(void)
{
	for (unsigned i = 0; i < 10; i++) {
		uint8_t start[2] = { FTS_CMD_START1, FTS_CMD_START2 };
		uint8_t cmd = FTS_CMD_READ_ID;
		uint8_t id[2] = { 0, 0 };
		unsigned n = (i & 1) ? 2 : 1;

		fts_hw_reset();
		delay(12000);
		if (!fts_write_cmd(start, n, NULL, 0)) {
			continue;
		}
		delay(n == 2 ? 12000 : 8000);
		if (!fts_read_cmd(&cmd, 1, id, 2)) {
			continue;
		}
		if (id[0] == FTS_BOOT_ID_H && id[1] == FTS_BOOT_ID_L) {
			redwood_tl("fts: boot ID 0x%02x%02x after reset\n", id[0], id[1]);
			return true;
		}
		redwood_tl("fts: boot ID 0x%02x%02x is not 0x%02x%02x\n",
		    id[0], id[1], FTS_BOOT_ID_H, FTS_BOOT_ID_L);
	}
	return false;
}

/*
 * The 0x8719's setting in focaltech_flash.c has fd_check=1: with the ROM answering the
 * fast-download probe (register 0xDB >= 0x18 and 0xF2 returning 0x55), a packet is
 * 32,752 bytes; without it, 4,092 bytes with a 3 ms pause between packets.
 */
static bool
fts_fast_download(void)
{
	uint8_t db = 0, f2[2] = { 0, 0 };
	uint8_t cmd[6] = { 0xF2, 0x00, 0x78, 0x0A, 0x00, 0x02 };

	if (!fts_read_reg(0xDB, &db)) {
		return false;
	}
	if (!fts_read_cmd(cmd, sizeof(cmd), f2, sizeof(f2))) {
		return false;
	}
	redwood_tl("fts: fast-download probe 0xdb=0x%02x 0xf2=0x%02x\n", db, f2[0]);
	return db >= 0x18 && f2[0] == 0x55;
}

/*
 * The application image's length is in its own header at 0x100: two bytes and their
 * complement. The vendor writes exactly that many bytes from the image's start to PRAM
 * address 0, in 0xAE packets -- address and length big-endian, then the data.
 */
static bool
fts_pram_write(void)
{
	uint16_t len = ((uint16_t)fts_fw_app[0x100] << 8) | fts_fw_app[0x101];
	uint16_t len_n = ((uint16_t)fts_fw_app[0x102] << 8) | fts_fw_app[0x103];
	uint32_t packet = fts_fast_download() ? FTS_FLASH_PACKET : FTS_SLOW_PACKET;
	bool fast = packet == FTS_FLASH_PACKET;
	uint32_t at = 0;

	if ((uint16_t)(len + len_n) != 0xFFFF || len != FTS_FW_APP_LEN) {
		redwood_tl("fts: firmware header says %u/0x%04x, expected %u\n",
		    len, len_n, FTS_FW_APP_LEN);
		return false;
	}

	redwood_tl("fts: writing %u bytes to PRAM, %u-byte packets%s\n",
	    len, packet, fast ? " (fast download)" : "");

	while (at < len) {
		uint32_t n = len - at;
		uint8_t cmd[6];

		if (n > packet) {
			n = packet;
		}
		cmd[0] = FTS_ROMBOOT_WRITE;
		cmd[1] = (at >> 16) & 0xFF;
		cmd[2] = (at >> 8) & 0xFF;
		cmd[3] = at & 0xFF;
		cmd[4] = (n >> 8) & 0xFF;
		cmd[5] = n & 0xFF;

		if (!fts_write_cmd(cmd, sizeof(cmd), &fts_fw_app[at], n)) {
			redwood_tl("fts: PRAM write failed at %u of %u\n", at, len);
			return false;
		}
		if (!fast) {
			delay(3000);
		}
		at += n;
	}
	return true;
}

/*
 * The chip's ROM computes the same 16-bit ECC over the bytes it has received, and the
 * driver compares it with its own: 0xCC sets the range, 0xCE is polled until it reads
 * 0x00, 0xCD returns the ROM's value (two bytes, big endian).
 */
static bool
fts_ecc_check(void)
{
	uint32_t len = FTS_FW_APP_LEN;
	uint8_t cmd[7] = {
		FTS_ROMBOOT_ECC,
		0, 0, 0,
		(len >> 16) & 0xFF, (len >> 8) & 0xFF, len & 0xFF,
	};
	uint8_t finish = FTS_ROMBOOT_ECC_FIN;
	uint8_t get = FTS_ROMBOOT_ECC_GET;
	uint8_t value = 0xFF;
	uint8_t got[2] = { 0, 0 };
	uint16_t tp, host;

	if (!fts_write_cmd(cmd, sizeof(cmd), NULL, 0)) {
		redwood_tl("fts: ECC start command failed\n");
		return false;
	}
	delay(2000);

	for (unsigned i = 0; i < 200; i++) {
		if (fts_read_cmd(&finish, 1, &value, 1) && value == 0x00) {
			break;
		}
		delay(1000);
	}
	if (value != 0x00) {
		redwood_tl("fts: ECC did not finish (0x%02x)\n", value);
		return false;
	}

	if (!fts_read_cmd(&get, 1, got, 2)) {
		redwood_tl("fts: ECC read failed\n");
		return false;
	}
	tp = ((uint16_t)got[0] << 8) | got[1];
	host = fts_ecc16(fts_fw_app, len);
	redwood_tl("fts: ECC in chip 0x%04x, in host 0x%04x\n", tp, host);
	return tp == host;
}

static bool
fts_start_app(void)
{
	uint8_t cmd = FTS_ROMBOOT_APP;

	if (!fts_write_cmd(&cmd, 1, NULL, 0)) {
		redwood_tl("fts: start-application command failed\n");
		return false;
	}
	fts_boot_mode = false;
	return true;
}

/* The application needs a moment to start scanning and answer in its own framing. */
static bool
fts_wait_app(void)
{
	uint8_t idh = 0, idl = 0;

	for (unsigned i = 0; i < 100; i++) {
		if (fts_read_reg(FTS_REG_CHIP_ID, &idh) &&
		    fts_read_reg(FTS_REG_CHIP_ID2, &idl) &&
		    idh == FTS_BOOT_ID_H && idl == FTS_BOOT_ID_L) {
			return true;
		}
		delay(10000);
	}
	return false;
}

/*
 * Reset, enter the ROM, load the application, start it -- the whole of what the Android
 * driver's automatic firmware upgrade does on every boot. Retried three times, as the
 * vendor's fts_fw_download does; a wrong ECC or a lost boot ID is worth another reset.
 */
static bool
fts_bringup(void)
{
	for (unsigned attempt = 0; attempt < 3; attempt++) {
		fts_boot_mode = true;
		if (!fts_enter_boot()) {
			continue;
		}
		if (!fts_pram_write()) {
			redwood_tl("fts: firmware download attempt %u failed\n", attempt + 1);
			continue;
		}
		if (!fts_ecc_check()) {
			redwood_tl("fts: firmware check attempt %u failed\n", attempt + 1);
			continue;
		}
		if (!fts_start_app()) {
			continue;
		}
		if (!fts_wait_app()) {
			redwood_tl("fts: application did not answer on attempt %u\n", attempt + 1);
			continue;
		}
		redwood_tl("fts: application running after reset (attempt %u)\n", attempt + 1);
		return true;
	}
	return false;
}

static void
fts_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint32_t poll_us = 4000, log = 0;
	uint8_t report[REPORT_BYTES];
	uint32_t bad = 0, recoveries = 0;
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

	/*
	 * VLDO28, the rail the panel's device tree names as the chip's supply: an unpowered
	 * controller answers nothing, and the pins alone cannot tell that apart from a wrong
	 * protocol. The vendor powers it while reset is held low, so give it a moment here too.
	 */
	(void)redwood_vldo28_enable();
	delay(20000);

	ready = fts_bringup();
	if (!ready) {
		redwood_tl("fts: bring-up failed, still trying\n");
	}

	printf("fts: FocalTech FT8719 thread running (poll %u us, IRQ initial %u)\n", poll_us, irq_get());

	for (uint32_t tick = 1;; tick++) {
		bool any_down = false, assert = !irq_get();

		if (!ready) {
			if (tick % 500 == 0) {
				ready = fts_bringup();
				if (ready) {
					printf("fts: bring-up succeeded on a later try\n");
				}
			}
			delay(poll_us);
			continue;
		}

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
			 * A reset (ESD, or the screen blanked in a way the chip mirrors) puts
			 * the chip back into its ROM, where it needs the application again. A
			 * finger that is down is never interrupted by that.
			 */
		} else if (++bad >= 25 && !any_down && recoveries < 8) {
			printf("fts: %u bad reads, resetting and reloading the controller\n", bad);
			redwood_tl("fts: %u bad reads (last %02x %02x %02x %02x %02x %02x %02x %02x), "
			    "resetting and reloading\n",
			    bad, last_rx[0], last_rx[1], last_rx[2], last_rx[3],
			    last_rx[4], last_rx[5], last_rx[6], last_rx[7]);
			fts_release_all();
			ready = fts_bringup();
			recoveries++;
			bad = 0;
			if (!ready) {
				redwood_tl("fts: reload failed; will try again\n");
			}
		}

		if (tick % 5000 == 0 && log) {
			printf("fts: tick %u, ready %u, IRQ %u, events %u, recoveries %u\n",
			    tick, ready, irq_get(), touch_events, recoveries);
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
