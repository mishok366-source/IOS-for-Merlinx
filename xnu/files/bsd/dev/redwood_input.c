/*
 * /dev/redwood-touch: a queue of touch samples (see sys/redwood_input.h).
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <miscfs/devfs/devfs.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/redwood_input.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <pexpert/pexpert.h>

#define TOUCH_QUEUE     512             /* records; a power of two */

/*
 * Boot-arg touch_lat=1: for measuring how long a touch takes to reach the panel, a line for every
 * sample posted ("tl: p TYPE FINGER X Y at US", the time in microseconds of mach_absolute_time),
 * to be matched with the window server's lines about reading it (userland/src/inject.c), drawing
 * (eagl.c) and the display driver's about the frame (MiniIOMobileFramebuffer.cpp): see
 * tools/latency.py.
 */
static uint32_t touch_lat = 2;          /* 2: not yet looked up */

extern void loader_log_line(const char *line);
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern int (*PE_halt_restart)(unsigned int type);

#define MTK_TOPRGU_PHYS     0x10007000
#define MTK_TOPRGU_SWRST    0x14
#define MTK_TOPRGU_SWRST_KEY 0x1209u
static vm_offset_t toprgu_va;

/*
 * Power-off is the PMIC's, not the SoC's. The MT6358 keeps its own rails up while bit 0 of
 * PPCCTL0 (0x0a08 at the PMIC's register base, "power hold") is set, and drops power when
 * it is cleared -- what Linux's mt6358_power_off does (drivers/mfd/mt6358-core.c). TOPRGU's
 * software reset only restarts the SoC: the PMIC keeps every rail, the panel's backlight
 * among them, lit, which is the screen that stays on after a shutdown. So halt clears the
 * hold, and only falls back to the reset if the PMIC has not cut power a second later.
 *
 * The wrapper at 0x1000d000 is the one redwood_mtkbatt.c, redwood_connsys.c and
 * redwood_mtkcam.c use; redwood_pwrap_lock() keeps them from interleaving with this.
 */
extern void redwood_pwrap_lock(void);
extern void redwood_pwrap_unlock(void);
extern int redwood_pwrap_try_lock(void);

#define MTK_PWRAP_PHYS      0x1000d000
#define PWRAP_WACS2_CMD     0xc20
#define PWRAP_WACS2_RDATA   0xc24
#define PWRAP_WACS2_VLDCLR  0xc28
#define PWRAP_FSM(r)        (((r) >> 16) & 7u)
#define PWRAP_FSM_IDLE      0
#define PWRAP_FSM_WFVLDCLR  6

#define MT6358_PPCCTL0      0x0a08
#define MT6358_PWRHOLD      1u

static vm_offset_t pwrap_va;

static bool
pwrap_wait(uint32_t state)
{
	for (unsigned spin = 0; spin < 200000; spin++) {
		if (PWRAP_FSM(*(volatile uint32_t *)(pwrap_va + PWRAP_WACS2_RDATA)) == state) {
			return true;
		}
	}
	return false;
}

static bool
pwrap_read(uint32_t reg, uint16_t *value)
{
	if (!pwrap_wait(PWRAP_FSM_IDLE)) {
		return false;
	}
	*(volatile uint32_t *)(pwrap_va + PWRAP_WACS2_CMD) = (reg >> 1) << 16;
	if (!pwrap_wait(PWRAP_FSM_WFVLDCLR)) {
		return false;
	}
	*value = (uint16_t)*(volatile uint32_t *)(pwrap_va + PWRAP_WACS2_RDATA);
	*(volatile uint32_t *)(pwrap_va + PWRAP_WACS2_VLDCLR) = 1;
	return true;
}

static bool
pwrap_write(uint32_t reg, uint16_t value)
{
	if (!pwrap_wait(PWRAP_FSM_IDLE)) {
		return false;
	}
	*(volatile uint32_t *)(pwrap_va + PWRAP_WACS2_CMD) =
	    (1u << 31) | ((reg >> 1) << 16) | (value & 0xffff);
	return pwrap_wait(PWRAP_FSM_IDLE);
}

/* Clear the power hold. If it takes, the phone is off before this returns. */
static void
mt6358_power_off(void)
{
	uint16_t hold = 0;
	bool locked;

	if (pwrap_va == 0) {
		pwrap_va = ml_io_map(MTK_PWRAP_PHYS, 0x1000);
	}
	if (pwrap_va == 0) {
		return;
	}
	/*
	 * A try, not a wait: this runs on the way down, and the owner of the wrapper may be a
	 * thread that is not going to run again. A lost race here only costs one fallback reset.
	 */
	locked = redwood_pwrap_try_lock() != 0;
	if (pwrap_read(MT6358_PPCCTL0, &hold)) {
		pwrap_write(MT6358_PPCCTL0, (uint16_t)(hold & ~MT6358_PWRHOLD));
	} else {
		pwrap_write(MT6358_PPCCTL0, 0);
	}
	if (locked) {
		redwood_pwrap_unlock();
	}
	__asm__ volatile("dsb sy");
}

static int
mtk_halt_restart(unsigned int type)
{
	bool known = type == 0 /* kPEHaltCPU */ || type == 1 /* kPERestartCPU */ ||
	    type == 5 /* kPEPanicRestartCPU */;

	if (!known) {
		return -1;
	}
	if (type == 0) {
		mt6358_power_off();
		/* The PMIC cuts within milliseconds; give it a second before resetting instead. */
		for (unsigned i = 0; i < 1000; i++) {
			delay(1000);
		}
	}
	if (toprgu_va != 0) {
		*(volatile uint32_t *)(toprgu_va + MTK_TOPRGU_SWRST) = MTK_TOPRGU_SWRST_KEY;
		__asm__ volatile("dsb sy; isb" ::: "memory");
		for (;;) {
			__asm__ volatile("wfe");
		}
	}
	return -1;
}

/*
 * A "tl:" line, for the kernel's drivers: into the loader's log as it is written -- the kernel's own
 * log keeps only the last of a run, and a live look at the loader's (XL_FOLLOW) then misses nothing.
 */
void redwood_tl(const char *format, ...) __printflike(1, 2);

void
redwood_tl(const char *format, ...)
{
	char line[192];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	loader_log_line(line);
}

static bool
latency_lines(void)
{
	if (touch_lat == 2) {
		uint32_t on = 0;

		touch_lat = PE_parse_boot_argn("touch_lat", &on, sizeof(on)) && on != 0;
	}
	return touch_lat != 0;
}

static LCK_GRP_DECLARE(touch_lck_grp, "redwood-touch");
static LCK_MTX_DECLARE(touch_lock, &touch_lck_grp);
static struct redwood_touch touch_queue[TOUCH_QUEUE];
static uint32_t touch_head, touch_tail;        /* read from head, add at tail */

/*
 * The way out when nothing else is at hand: five fingers held on the screen for a second and a
 * half end the run -- control goes back to the loader, as when loader_return_after expires.
 * Only a driver's fingers count, not samples a program writes to the device.
 */
#define EXIT_FINGERS    5
#define EXIT_HOLD_MS    1500

extern void loader_return(void);

static thread_call_t exit_call;
static uint32_t fingers_down;           /* one bit for each finger a driver says is down */

static void
exit_hold_elapsed(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	printf("\n--- %d fingers held on the screen for %d ms: back to the loader ---\n", EXIT_FINGERS, EXIT_HOLD_MS);
	redwood_adreno_stop();
	loader_return();
}

/* With touch_lock held. */
static void
count_fingers(uint32_t type, uint32_t finger)
{
	int before = __builtin_popcount(fingers_down), now;
	uint64_t deadline;

	if (finger >= 32 || exit_call == NULL || (type != REDWOOD_TOUCH_DOWN && type != REDWOOD_TOUCH_UP)) {
		return;
	}
	if (type == REDWOOD_TOUCH_DOWN) {
		fingers_down |= 1u << finger;
	} else {
		fingers_down &= ~(1u << finger);
	}
	now = __builtin_popcount(fingers_down);
	if (now >= EXIT_FINGERS && before < EXIT_FINGERS) {
		clock_interval_to_deadline(EXIT_HOLD_MS, NSEC_PER_MSEC, &deadline);
		thread_call_enter_delayed(exit_call, deadline);
	} else if (now < EXIT_FINGERS && before >= EXIT_FINGERS) {
		thread_call_cancel(exit_call);
	}
}

static void
touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y, bool from_driver)
{
	struct redwood_touch *t;

	lck_mtx_lock(&touch_lock);
	if (touch_tail - touch_head == TOUCH_QUEUE) {
		touch_head++;                   /* nobody reads: drop the oldest */
	}
	t = &touch_queue[touch_tail++ % TOUCH_QUEUE];
	t->time = mach_absolute_time();
	if (latency_lines()) {
		uint64_t ns;

		absolutetime_to_nanoseconds(t->time, &ns);
		redwood_tl("tl: p %u %u %u %u at %llu\n", type, finger, x, y, ns / 1000);
	}
	t->type = type;
	t->finger = finger;
	t->x = x > 65535 ? 65535 : x;
	t->y = y > 65535 ? 65535 : y;
	if (from_driver) {
		count_fingers(type, finger);
	}
	lck_mtx_unlock(&touch_lock);
	wakeup(&touch_queue);
}

void
redwood_touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y)
{
	touch_post(type, finger, x, y, true);
}

static int
touch_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
touch_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
touch_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct redwood_touch t;
	int error = 0, moved = 0;

	lck_mtx_lock(&touch_lock);
	while (touch_head == touch_tail) {
		error = msleep(&touch_queue, &touch_lock, PZERO | PCATCH, "redwood-touch", NULL);
		if (error) {
			lck_mtx_unlock(&touch_lock);
			return error;
		}
	}
	while (touch_head != touch_tail && uio_resid(uio) >= (user_ssize_t)sizeof(t)) {
		t = touch_queue[touch_head++ % TOUCH_QUEUE];
		lck_mtx_unlock(&touch_lock);
		error = uiomove((caddr_t)&t, sizeof(t), uio);
		lck_mtx_lock(&touch_lock);
		if (error) {
			break;
		}
		moved++;
	}
	lck_mtx_unlock(&touch_lock);
	return moved ? 0 : error;
}

static int
touch_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct redwood_touch t;
	int error = 0;

	while (uio_resid(uio) >= (user_ssize_t)sizeof(t)) {
		error = uiomove((caddr_t)&t, sizeof(t), uio);
		if (error) {
			break;
		}
		if (t.type < REDWOOD_TOUCH_DOWN || t.type > REDWOOD_BUTTON_UP) {
			return EINVAL;
		}
		touch_post(t.type, t.finger, t.x, t.y, false);
	}
	return error;
}

static const struct cdevsw touch_cdevsw = {
	.d_open = touch_open, .d_close = touch_close, .d_read = touch_read, .d_write = touch_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

void
redwood_input_init(void)
{
	int major = cdevsw_add(-1, &touch_cdevsw);

	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "redwood-touch") == NULL) {
		printf("redwood-touch: cannot create the device\n");
	}
	exit_call = thread_call_allocate(exit_hold_elapsed, NULL);
	redwood_cpufreq_init();
	redwood_virtio_input_init();
	redwood_goodix_init();
	redwood_tcm_init();
	redwood_nvt_init();
	redwood_fts_init();
	redwood_buttons_init();
	redwood_mtkkeys_init();
	redwood_musb_init();
	if (toprgu_va == 0) {
		toprgu_va = ml_io_map(MTK_TOPRGU_PHYS, 0x1000);
	}
	if (toprgu_va != 0 && PE_halt_restart == NULL) {
		PE_halt_restart = mtk_halt_restart;
	}
	redwood_battery_init();
	redwood_ufs_init();
	redwood_net_init();
	redwood_adreno_init();
	redwood_mali_init();
	redwood_connsys_init();
	redwood_scp_init();
	redwood_mtkcam_skel_init();
	redwood_mtkbatt_init();
	redwood_wifi_init();
	redwood_adsp_init();
}

/* One transaction at a time on the PMIC wrapper (redwood_mtkcam.c, redwood_mtkkeys.c, redwood_connsys.c each drive its WACS2 channel by hand). */
static LCK_GRP_DECLARE(redwood_pwrap_grp, "redwood-pwrap");
static LCK_MTX_DECLARE(redwood_pwrap_mtx, &redwood_pwrap_grp);

void
redwood_pwrap_lock(void)
{
	lck_mtx_lock(&redwood_pwrap_mtx);
}

void
redwood_pwrap_unlock(void)
{
	lck_mtx_unlock(&redwood_pwrap_mtx);
}

int
redwood_pwrap_try_lock(void)
{
	return lck_mtx_try_lock(&redwood_pwrap_mtx);
}
