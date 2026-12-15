/* PC gameport and analog joystick state (see gameport.c). */
#ifndef GAMEPORT_H
#define GAMEPORT_H

struct joystick_state {
	unsigned int axis_us[4];    /* pulse width in microseconds, or ~0u */
	unsigned int present_mask;  /* bit N: axis N produced a pulse */
	unsigned int buttons;       /* bit 0..3 = port button lines (active high) */
};

int gameport_init(void);
int gameport_present(void);
unsigned int gameport_io(void);
void joystick_read(struct joystick_state *st);

#endif
