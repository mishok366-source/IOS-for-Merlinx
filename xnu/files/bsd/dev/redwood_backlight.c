/*
 * The panel's backlight of the Xiaomi Redmi Note 9 (merlin / merlinx, MT6768 Helio G85), for
 * shutting the light off with the display instead of leaving it on (kFBMethodRequestPowerChange
 * used to be answered with success and nothing done, so a locked screen kept its light).
 *
 * The phone's device tree (dtbo.img, fragment@19) puts two backlight controllers on I2C0
 * (SDA GPIO82, SCL GPIO83) -- one is on a board, the other is not, the two panel variants:
 *
 *   lm3697@36   TI LM3697, "ti,lm3697", strings on control bank A (led-sources = <0 1 2>),
 *               enabled by GPIO160, brightness 11 bits in 0x20/0x21 (A) and 0x22/0x23 (B),
 *               banks enabled in 0x24 (bit 0 A, bit 1 B)
 *   ktd@37      Kinetic KTD3137, "ktd,ktd3137", device ID in 0x00, mode in 0x02, current/bits
 *               in 0x03, brightness 11 bits in 0x04 (bits 2:0) and 0x05 (bits 10:3), channel
 *               enables in 0x06, and off as the vendor's driver does it: 0x07 = 0x44,
 *               0x02 = 0x98 (on: 0x02 = 0xa9)
 *
 * The I2C is done by hand, as for the haptic motor and the amplifiers: the two pins are taken
 * out of whatever function the bootloader left them in, kept as GPIO with a pull-up for the rest
 * of the run (nothing else in this port uses I2C0), and the lines are driven open-drain-like.
 *
 * Nothing is touched unless a boot-arg asks for it:
 *
 *   backlight=1   probe both addresses, log what answers, and drive it; then the display's own
 *                 power changes turn the light off and on (kFBMethodRequestPowerChange).
 *   backlight=2   the same probe, but the light is left on whatever the display asks (a look).
 *   bl_level=N    brightness to turn on at, 1..255 (default 255, full)
 *
 * kern.redwood_backlight: 0 light off, 1..255 on at that level (what a test from the prefix can
 * use without rebuilding; a display power change goes back to bl_level).
 */
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/redwood_backlight.h>
#include <sys/systm.h>
#include <sys/sysctl.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void loader_log_line(const char *line);

/* every line to the loader's log as well (console output is not reliable this early) */
static int say(const char *format, ...) __printflike(1, 2);

static int
say(const char *format, ...)
{
	char line[240];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	printf("%s", line);
	loader_log_line(line);
	return length;
}

static inline uint32_t
rd(vm_offset_t address)
{
	return *(volatile uint32_t *)address;
}

static inline void
wr(vm_offset_t address, uint32_t value)
{
	*(volatile uint32_t *)address = value;
}

static void
spin_us(uint32_t us)
{
	uint64_t until;

	nanoseconds_to_absolutetime((uint64_t)us * NSEC_PER_USEC, &until);
	until += mach_absolute_time();
	while (mach_absolute_time() < until) {
	}
}

/* ---- pins ------------------------------------------------------------------------------------------ */

#define TLMM_PHYS               0x0f100000UL
#define TLMM_SIZE               0x100000UL
#define GPIO_CFG(n)             (tlmm + 0x1000UL * (n))         /* [1:0] pull, [5:2] function, [8:6] drive, [9] output */
#define GPIO_IO(n)              (tlmm + 0x1000UL * (n) + 4)     /* bit 0 in, bit 1 out */
#define CFG_PULL_UP             3
#define CFG_OUTPUT              (1u << 9)

#define PIN_SDA                 82      /* qupv3_se0_i2c (i2c0): GPIO82 data, GPIO83 clock */
#define PIN_SCL                 83
#define PIN_ENABLE              160     /* lm3697@36: enable-gpios = <&pio 160 0> */

static vm_offset_t tlmm;

/* ---- the two chips -------------------------------------------------------------------------------- */

#define LM_ADDRESS              0x36
#define KTD_ADDRESS             0x37
#define KTD_ALT_ADDRESS         0x36      /* the vendor's KTD3137 driver forces 0x36, whatever the DTs say */

#define LM_CTRL_A_BRT_LSB       0x20
#define LM_CTRL_A_BRT_MSB       0x21
#define LM_CTRL_B_BRT_LSB       0x22
#define LM_CTRL_B_BRT_MSB       0x23
#define LM_CTRL_ENABLE          0x24
#define LM_CTRL_A_EN            (1u << 0)
#define LM_CTRL_B_EN            (1u << 1)

#define KTD_REG_DEV_ID          0x00
#define KTD_REG_MODE            0x02
#define KTD_REG_CONTROL         0x03
#define KTD_REG_RATIO_LSB       0x04
#define KTD_REG_RATIO_MSB       0x05
#define KTD_REG_PWM             0x06
#define KTD_REG_RAMP_ON         0x07
#define KTD_REG_TRANS_RAMP      0x08
#define KTD_REG_STATUS          0x0a

enum {
	NO_CHIP,
	CHIP_LM3697,
	CHIP_KTD3137,
};

static int chip;
static uint8_t chip_address;
static int enabled;                     /* boot-arg backlight= was given */
static int leave_on;                    /* backlight=2: a look, the light is not turned off */
static int level = 255;                 /* brightness to turn on at */
static int is_on;

/* ---- I2C by hand (as in redwood_haptic.c) ---------------------------------------------------------- */

static void
half_bit(void)
{
	spin_us(5);                     /* 100 kHz at most */
}

static void
line(unsigned pin, bool high)
{
	wr(GPIO_IO(pin), 0);
	wr(GPIO_CFG(pin), CFG_PULL_UP | (high ? 0 : CFG_OUTPUT));
}

static bool
level_of(unsigned pin)
{
	return rd(GPIO_IO(pin)) & 1;
}

static void
i2c_start(void)
{
	line(PIN_SDA, true);
	line(PIN_SCL, true);
	half_bit();
	line(PIN_SDA, false);
	half_bit();
	line(PIN_SCL, false);
	half_bit();
}

static void
i2c_stop(void)
{
	line(PIN_SDA, false);
	half_bit();
	line(PIN_SCL, true);
	half_bit();
	line(PIN_SDA, true);
	half_bit();
}

static bool
i2c_bit(bool out)
{
	bool in;

	line(PIN_SDA, out);
	half_bit();
	line(PIN_SCL, true);
	for (unsigned stretched = 0; !level_of(PIN_SCL) && stretched < 100; stretched++) {
		half_bit();
	}
	half_bit();
	in = level_of(PIN_SDA);
	line(PIN_SCL, false);
	return in;
}

static bool
i2c_write(uint8_t byte)
{
	for (int bit = 7; bit >= 0; bit--) {
		i2c_bit((byte >> bit) & 1);
	}
	return !i2c_bit(true);
}

static uint8_t
i2c_read(bool more)
{
	uint8_t byte = 0;

	for (int bit = 7; bit >= 0; bit--) {
		byte = (uint8_t)(byte << 1 | i2c_bit(true));
	}
	i2c_bit(!more);
	return byte;
}

static bool
reg_write(uint8_t address, uint8_t reg, uint8_t value)
{
	bool answered;

	i2c_start();
	answered = i2c_write((uint8_t)(address << 1)) && i2c_write(reg) && i2c_write(value);
	i2c_stop();
	return answered;
}

static bool
reg_read(uint8_t address, uint8_t reg, uint8_t *value)
{
	bool answered;

	i2c_start();
	answered = i2c_write((uint8_t)(address << 1)) && i2c_write(reg);
	if (answered) {
		i2c_start();
		answered = i2c_write((uint8_t)(address << 1 | 1));
	}
	if (answered) {
		*value = i2c_read(false);
	}
	i2c_stop();
	return answered;
}

/* Does anything acknowledge this address at all? */
static bool
present(uint8_t address)
{
	bool answered;

	i2c_start();
	answered = i2c_write((uint8_t)(address << 1));
	i2c_stop();
	return answered;
}

/*
 * The LM3697 and the KTD3137 share an address in one of their variants, so the address alone does
 * not say which: 0x24 is a two-bit register of the LM3697 (the banks' enable) and nothing on the
 * KTD3137, and it reads back what was written there.
 */
static bool
lm3697_at(uint8_t address)
{
	uint8_t value = 0xff;

	if (!present(address)) {
		return false;
	}
	if (!reg_write(address, LM_CTRL_ENABLE, 0x01)) {
		return false;
	}
	if (!reg_read(address, LM_CTRL_ENABLE, &value)) {
		return false;
	}
	return (value & 0x03) == 0x01;
}

/* ---- brightness ------------------------------------------------------------------------------------ */

/* 0..255 as the chips' 11 bits, 0..2047 */
static uint32_t
eleven_bit(int brightness)
{
	if (brightness <= 0) {
		return 0;
	}
	if (brightness > 255) {
		brightness = 255;
	}
	return (uint32_t)brightness * 2047 / 255;
}

static bool
lm3697_level(int brightness)
{
	uint32_t value = eleven_bit(brightness);
	uint8_t lsb = (uint8_t)(value & 0xff), msb = (uint8_t)(value >> 8);

	return reg_write(chip_address, LM_CTRL_A_BRT_LSB, lsb) &&
	    reg_write(chip_address, LM_CTRL_A_BRT_MSB, msb) &&
	    reg_write(chip_address, LM_CTRL_B_BRT_LSB, lsb) &&
	    reg_write(chip_address, LM_CTRL_B_BRT_MSB, msb) &&
	    reg_write(chip_address, LM_CTRL_ENABLE, brightness > 0 ? (LM_CTRL_A_EN | LM_CTRL_B_EN) : 0);
}

static bool
ktd3137_level(int brightness)
{
	uint32_t value = eleven_bit(brightness);

	if (brightness <= 0) {
		/* the vendor's own off: ramp down, then the channels off */
		return reg_write(chip_address, KTD_REG_RAMP_ON, 0x44) &&
		    reg_write(chip_address, KTD_REG_MODE, 0x98);
	}
	/* the vendor's on: channel current (0xa9 = 21.8 mA), all channels, full 11-bit ratio */
	return reg_write(chip_address, KTD_REG_MODE, 0xa9) &&
	    reg_write(chip_address, KTD_REG_PWM, 0x9f) &&
	    reg_write(chip_address, KTD_REG_RATIO_LSB, (uint8_t)(value & 0x07)) &&
	    reg_write(chip_address, KTD_REG_RATIO_MSB, (uint8_t)(value >> 3));
}

static bool
set_level(int brightness)
{
	bool ok;

	if (chip == NO_CHIP) {
		return false;
	}
	if (brightness < 0) {
		brightness = 0;
	}
	if (brightness > 255) {
		brightness = 255;
	}
	ok = chip == CHIP_LM3697 ? lm3697_level(brightness) : ktd3137_level(brightness);
	if (ok) {
		is_on = brightness > 0;
	}
	return ok;
}

/* ---- the sysctl (kern.redwood_backlight) ----------------------------------------------------------- */

static int
redwood_backlight_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = is_on ? level : 0, error;

	error = sysctl_handle_int(oidp, &value, 0, req);
	if (error == 0 && req->newptr != USER_ADDR_NULL) {
		level = value;
		(void)set_level(value);
	}
	return error;
}

SYSCTL_PROC(_kern, OID_AUTO, redwood_backlight, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0,
    redwood_backlight_sysctl, "I", "the panel's backlight: 0 off, 1..255 on");

/* ---- what the framebuffer asks --------------------------------------------------------------------- */

void
redwood_backlight_power(int on)
{
	if (!enabled || chip == NO_CHIP || leave_on) {
		return;
	}
	if (on && !is_on) {
		say("backlight: display on\n");
		(void)set_level(level);
	} else if (!on && is_on) {
		say("backlight: display off\n");
		(void)set_level(0);
	}
}

/* ---- at boot --------------------------------------------------------------------------------------- */

/*
 * Who is on the bus? Both addresses are asked, and what each answers at register 0x00 -- the
 * LM3697's revision, the KTD3137's device id -- is logged whether or not a chip is taken. An
 * address that answers is taken for the KTD3137 unless 0x24 reads back what is written there,
 * which is the LM3697's bank enable and nothing on the KTD3137.
 */
static bool
probe(void)
{
	uint8_t at36 = 0, at37 = 0;
	bool has36 = present(LM_ADDRESS), has37 = present(KTD_ADDRESS);

	chip = NO_CHIP;
	if (!has36 && !has37) {
		return false;
	}
	if (has36) {
		(void)reg_read(LM_ADDRESS, 0x00, &at36);
	}
	if (has37) {
		(void)reg_read(KTD_ADDRESS, 0x00, &at37);
	}
	say("backlight: i2c0: 0x%02x %s (0x00 = 0x%02x), 0x%02x %s (0x00 = 0x%02x)\n",
	    LM_ADDRESS, has36 ? "answers" : "silent", at36, KTD_ADDRESS, has37 ? "answers" : "silent", at37);

	if (has36 && lm3697_at(LM_ADDRESS)) {
		chip = CHIP_LM3697;
		chip_address = LM_ADDRESS;
	} else if (has37 && lm3697_at(KTD_ADDRESS)) {
		chip = CHIP_LM3697;
		chip_address = KTD_ADDRESS;
	} else if (has36) {
		chip = CHIP_KTD3137;
		chip_address = LM_ADDRESS;
	} else {
		chip = CHIP_KTD3137;
		chip_address = KTD_ADDRESS;
	}
	return true;
}

void
redwood_backlight_init(void)
{
	uint32_t ask = 0;
	uint8_t id = 0;

	if (!PE_parse_boot_argn("backlight", &ask, sizeof(ask)) || ask == 0) {
		return;
	}
	leave_on = ask >= 2;
	PE_parse_boot_argn("bl_level", &level, sizeof(level));

	tlmm = ml_io_map(TLMM_PHYS, TLMM_SIZE);
	if (tlmm == 0) {
		say("backlight: ml_io_map failed\n");
		return;
	}

	/* both I2C lines as GPIO inputs with a pull-up, and the bus at rest */
	line(PIN_SDA, true);
	line(PIN_SCL, true);
	half_bit();
	if (!level_of(PIN_SDA) || !level_of(PIN_SCL)) {
		say("backlight: i2c0 is not at rest (gpio%u reads %u, gpio%u reads %u): not touched\n",
		    PIN_SDA, level_of(PIN_SDA), PIN_SCL, level_of(PIN_SCL));
		return;
	}

	enabled = 1;

	/*
	 * The light is on at this point -- the bootloader turned the panel on -- so the chip is
	 * powered and enabled already, and its enable line is left as it is. Only when nothing
	 * answers is GPIO160 made an output and taken high, the way the device tree wires it.
	 */
	if (probe()) {
		say("backlight: found on gpio%u/%u as it was\n", PIN_SDA, PIN_SCL);
	} else {
		say("backlight: nothing answered at 0x%02x or 0x%02x; enabling gpio%u\n", LM_ADDRESS, KTD_ADDRESS, PIN_ENABLE);
		wr(GPIO_IO(PIN_ENABLE), 2);
		wr(GPIO_CFG(PIN_ENABLE), CFG_OUTPUT);
		spin_us(1000);
		(void)probe();
	}

	if (chip == NO_CHIP) {
		uint8_t at36 = 0, at37 = 0;

		(void)reg_read(LM_ADDRESS, 0x00, &at36);
		(void)reg_read(KTD_ADDRESS, 0x00, &at37);
		say("backlight: neither lm3697@0x36 nor ktd3137@0x37 answers on i2c0 (gpio%u/%u; 0x00 reads 0x%02x/0x%02x)\n",
		    PIN_SDA, PIN_SCL, at36, at37);
		return;
	}

	if (chip == CHIP_LM3697) {
		uint8_t rev = 0, enable = 0;

		(void)reg_read(chip_address, 0x00, &rev);
		(void)reg_read(chip_address, LM_CTRL_ENABLE, &enable);
		say("backlight: lm3697 at 0x%02x, rev 0x%02x, ctrl 0x%02x; %d strings on bank A\n",
		    chip_address, rev, enable, 3);
	} else {
		(void)reg_read(chip_address, KTD_REG_DEV_ID, &id);
		say("backlight: ktd3137 at 0x%02x, device id 0x%02x\n", chip_address, id);
	}

	say("backlight: %s at level %d\n", set_level(level) ? "on" : "could not be set", level);
}
