#ifndef _SYS_REDWOOD_BACKLIGHT_H_
#define _SYS_REDWOOD_BACKLIGHT_H_

/*
 * The panel's backlight of the Redmi Note 9 (merlin / merlinx): bsd/dev/redwood_backlight.c.
 * redwood_backlight_init() reads boot-arg backlight=N (0: nothing is touched, the default);
 * redwood_backlight_power() is what the framebuffer calls when the display is put to sleep
 * and woken (kFBMethodRequestPowerChange).
 */
void redwood_backlight_init(void);
void redwood_backlight_power(int on);

#endif /* _SYS_REDWOOD_BACKLIGHT_H_ */
