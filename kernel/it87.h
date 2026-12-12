/* Read-only ITE IT87xx / VIA VT1211 Super I/O hardware monitor. */
#ifndef IT87_H
#define IT87_H

#define IT87_TEMP_COUNT 3
#define IT87_FAN_COUNT  3

struct it87_info {
	int present;
	unsigned int chip_id;
	unsigned int base;
	unsigned int temp_enable;
	unsigned int temp_extra;
	int temp_c[IT87_TEMP_COUNT];
	unsigned int fan_rpm[IT87_FAN_COUNT];
};

void it87_read(struct it87_info *out);

/* CPU/board temperature from the first temperature channel, or -1 when the
 * Super I/O has no usable sensor.  Used as a fallback board sensor on CPUs
 * without a DTS (the VIA EPIA's C3 + VT1211). */
int it87_temp_c(void);

#endif
