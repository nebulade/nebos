/* Minimal HID report-descriptor parser for mouse reports.
 *
 * usbhid.c uses this to find a wheel (Generic Desktop usage 0x38) and the
 * exact bit offsets of the mouse fields.  A USB boot mouse has no wheel
 * field in its boot report, so a mouse whose report descriptor advertises
 * one is switched to report protocol and decoded through this layout.  When
 * the descriptor has no wheel, or the parser cannot make sense of it, the
 * caller keeps the fixed boot-protocol decoder.
 *
 * Only the Input items a mouse needs are interpreted (buttons, X, Y, Wheel);
 * the rest of the descriptor is skipped by its item size.  The parser is
 * freestanding and has a host test (make test-hid).
 *
 * The Logitech Unifying receiver's DJ interface carries a fixed mouse report
 * instead of a report descriptor layout; hid_dj_mouse_decode() decodes that
 * transport (short/long DJ report, device index, report type 2).
 */
#ifndef HID_REPORT_H
#define HID_REPORT_H

/* A report longer than this cannot be received through the interrupt-IN
 * path (USB_INT_MAX in usb_hcd.h), so the layout is rejected. */
#define HID_REPORT_MAX 32

/* Mouse layout flags. */
#define HID_ML_VALID        0x01u   /* X and Y found; layout usable */
#define HID_ML_HAS_ID       0x02u   /* reports start with report_id */
#define HID_ML_X_SIGNED     0x04u
#define HID_ML_Y_SIGNED     0x08u
#define HID_ML_WHEEL_SIGNED 0x10u

struct hid_mouse_layout {
	unsigned short x_off, y_off, wheel_off;   /* bits, after the ID byte */
	unsigned char x_size, y_size, wheel_size;
	unsigned char flags;
	unsigned char report_id;
	unsigned char report_bytes;               /* including the ID byte */
	unsigned char btn_bit[8];                 /* bit offset + 1, 0 = absent */
};

struct hid_mouse_frame {
	unsigned int buttons;   /* bit0 left, bit1 right, bit2 middle, ... */
	int dx, dy;             /* HID report values: +dy is down */
	int wheel;              /* notches, +1 = away from the user */
};

/* Logitech Unifying receiver DJ transport.  Report type 2 carries the
 * 16-button, 12-bit X/Y, wheel and AC Pan mouse report. */
#define HID_DJ_REPORT_SHORT  0x20u
#define HID_DJ_REPORT_LONG   0x21u
#define HID_DJ_TYPE_KEYBOARD 0x01u
#define HID_DJ_TYPE_MOUSE    0x02u
#define HID_DJ_MOUSE_MIN_LEN 10u

/* Parse a report descriptor.  Returns 1 and fills `out` when a mouse report
 * with X and Y was found; a layout with wheel_size != 0 also has a wheel.
 * Returns 0 for a descriptor that is not a usable mouse layout. */
int hid_parse_mouse(const unsigned char *desc, unsigned int len,
		    struct hid_mouse_layout *out);

/* Decode one report-protocol report through `layout`.  Returns 1 when the
 * report belongs to the mouse report ID and carries every field the layout
 * needs, 0 otherwise. */
int hid_mouse_decode(const struct hid_mouse_layout *layout,
		     const unsigned char *rep, unsigned int len,
		     struct hid_mouse_frame *out);

/* Decode one Logitech DJ mouse report (report ID 0x20/0x21, device index
 * 1..7, report type 2).  Returns 1 and fills `out` when the report is a
 * mouse report, 0 otherwise.  `out` uses the hid_mouse_decode() convention
 * (HID +y is down). */
int hid_dj_mouse_decode(const unsigned char *rep, unsigned int len,
			struct hid_mouse_frame *out);

/* The Unifying receiver's boot mouse interface (1) high-resolution layout:
 * report ID 2, 16 buttons, 12-bit X/Y, wheel and AC Pan.  usbhid.c uses it
 * when the receiver's report-descriptor request fails, so the pointer and
 * wheel still decode instead of being read as a 3-byte boot report. */
void hid_c52b_mouse_layout(struct hid_mouse_layout *out);

#endif
