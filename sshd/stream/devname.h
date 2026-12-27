/* devname.h - the name a device is known by, for "Connect to compute": the name the user recognises (the Bluetooth / device name), not a model code.
 * Windows: the Bluetooth radio's local name if a radio is present, else the computer name (physical DNS host name). Android: Settings.Global device_name,
 * else Settings.Secure bluetooth_name, else BluetoothAdapter.getName() only when the permission is already held, else Build.MODEL (through
 * plat_android_device_name in runtime/platform/android.c). Linux / macOS: the host name. */
#ifndef DEVNAME_H
#define DEVNAME_H
#include <stddef.h>

#define DEVNAME_LEN 48   /* bytes on the wire, NUL included */

/* Printable UTF-8 only (invalid sequences, control characters dropped), trimmed, cut on a character boundary to DEVNAME_LEN-1 bytes. Returns 1 when
 * anything is left; never leaves out empty: if nothing is, out = "Device" and 0 is returned. in and out may be the same buffer. */
int devname_clean(const char *in, char *out, size_t cap);
/* The device's own name, cleaned, never empty. source (may be NULL): where it came from, e.g. "Bluetooth radio", "computer name", "settings device_name". */
void devname_default(char *out, size_t cap, char *source, size_t source_cap);
/* typed wins: the name to use = typed (cleaned) when it has anything, else the device's own. source then says "typed". */
void devname_resolve(const char *typed, char *out, size_t cap, char *source, size_t source_cap);

#endif
