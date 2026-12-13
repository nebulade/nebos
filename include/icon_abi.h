/* UI icons and the NBICO1 icon bundle.
 *
 * Shared by ngui (user/lib/ngui: enum ngui_icon, ngui_icon()), the WM's
 * uwm_lib (enum uwm_icon, usurf_icon()) and the host tool tools/mkicons.c,
 * which rasterizes the Adwaita symbolic SVGs in assets/icons/adwaita/ into
 * /ramfs/icons/adwaita16.icn.
 *
 * ICON_LIST is an X-macro: X(ENUM_SUFFIX, "short name", "theme file").  The
 * order is the icon id and the order of the masks in the bundle, so append
 * only. */
#ifndef ICON_ABI_H
#define ICON_ABI_H

#define ICON_LIST(X) \
	X(FOLDER,        "folder",  "folder-symbolic")         \
	X(FILE,          "file",    "text-x-generic-symbolic") \
	X(DISK,          "disk",    "drive-harddisk-symbolic") \
	X(UP,            "up",      "go-up-symbolic")          \
	X(HOME,          "home",    "go-home-symbolic")        \
	X(REFRESH,       "refresh", "view-refresh-symbolic")   \
	X(PLUS,          "plus",    "list-add-symbolic")       \
	X(CHEVRON_LEFT,  "back",    "go-previous-symbolic")    \
	X(CHEVRON_RIGHT, "forward", "go-next-symbolic")        \
	X(STOP,          "stop",    "process-stop-symbolic")   \
	X(CLOSE,         "close",   "window-close-symbolic")   \
	X(SEARCH,        "search",  "system-search-symbolic")  \
	X(MENU,          "menu",    "open-menu-symbolic")      \
	X(BATTERY,       "battery", "battery-symbolic")         \
	X(AC,            "ac",      "ac-adapter-symbolic")      \
	X(NET_WIRED,     "wired",   "network-wired-symbolic")   \
	X(NET_WIRED_OFF, "wired-off", "network-wired-disconnected-symbolic") \
	X(NET_WIFI_0,    "wifi-0",  "network-wireless-signal-none-symbolic") \
	X(NET_WIFI_1,    "wifi-1",  "network-wireless-signal-weak-symbolic") \
	X(NET_WIFI_2,    "wifi-2",  "network-wireless-signal-ok-symbolic")   \
	X(NET_WIFI_3,    "wifi-3",  "network-wireless-signal-good-symbolic") \
	X(NET_WIFI_4,    "wifi-4",  "network-wireless-signal-excellent-symbolic") \
	X(NET_WIFI_OFF,  "wifi-off", "network-wireless-offline-symbolic") \
	X(NET_USB,       "usb",     "phone-symbolic")               \
	X(DOWNLOAD,      "download", "folder-download-symbolic")     \
	X(TRASH,         "trash",   "user-trash-symbolic")           \
	X(RENAME,        "rename",  "document-edit-symbolic")        \
	X(NEW_FOLDER,    "new-folder", "folder-new-symbolic")        \
	X(NEW_FILE,      "new-file", "document-new-symbolic")        \
	X(VIEW_GRID,     "grid",    "view-grid-symbolic")            \
	X(VIEW_LIST,     "list",    "view-list-symbolic")            \
	X(PLAY,          "play",    "media-playback-start-symbolic")  \
	X(PAUSE,         "pause",   "media-playback-pause-symbolic")  \
	X(MEDIA_STOP,    "media-stop", "media-playback-stop-symbolic") \
	X(VOLUME,        "volume",  "audio-volume-high-symbolic")

/* The NBICO1 bundle, read by ngui and the WM's uwm_lib. */
#define ICON_BUNDLE_PATH "/ramfs/icons/adwaita16.icn"

/* ---- NBICO1 bundle ------------------------------------------------------
 * [struct icon_file_hdr][count x size*size coverage bytes]
 * One 8-bit coverage mask per icon (0 = transparent, 255 = opaque), rows
 * top to bottom, in ICON_LIST order.  Symbolic icons are single-colour, so
 * the drawing side tints the mask with the theme colour.  Little-endian. */
#define ICON_FILE_MAGIC "NBICO1\0\0"

struct icon_file_hdr {
	char magic[8];
	unsigned short count;    /* number of masks */
	unsigned short size;     /* mask edge in px, e.g. 16 */
	unsigned int reserved;
};

#endif
