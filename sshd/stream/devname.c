/* devname.c - see devname.h */
#include "devname.h"

#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bluetoothapis.h>   /* link Bthprops.lib */
#elif defined(__ANDROID__)
int plat_android_device_name(char *out, size_t cap);   /* runtime/platform/android.c */
#else
#include <unistd.h>
#endif

/* length of the UTF-8 sequence at s (1..4) if it is valid and printable, else 0 */
static int utf8_ok(const unsigned char *s, size_t left) {
    unsigned c = s[0];
    if (c < 0x20 || c == 0x7f) return 0;
    if (c < 0x80) return 1;
    int n = c >= 0xf0 && c < 0xf5 ? 4 : c >= 0xe0 ? 3 : c >= 0xc2 && c < 0xe0 ? 2 : 0;
    if (!n || (size_t)n > left || c >= 0xf5) return 0;
    for (int i = 1; i < n; i++) if ((s[i] & 0xc0) != 0x80) return 0;
    unsigned cp = n == 2 ? ((c & 0x1f) << 6 | (s[1] & 0x3f)) : n == 3 ? ((c & 0x0f) << 12 | (s[1] & 0x3f) << 6 | (s[2] & 0x3f))
                                                                      : ((c & 0x07) << 18 | (s[1] & 0x3f) << 12 | (s[2] & 0x3f) << 6 | (s[3] & 0x3f));
    if ((n == 3 && cp < 0x800) || (n == 4 && (cp < 0x10000 || cp > 0x10ffff)) || (cp >= 0xd800 && cp < 0xe000) || (cp >= 0x80 && cp < 0xa0)) return 0;
    return n;
}
int devname_clean(const char *in, char *out, size_t cap) {
    char tmp[DEVNAME_LEN];
    size_t lim = cap < DEVNAME_LEN ? cap : DEVNAME_LEN, w = 0, n = strlen(in);
    if (lim == 0) return 0;
    for (size_t i = 0; i < n;) {
        int k = utf8_ok((const unsigned char *)in + i, n - i);
        if (!k) { i++; continue; }
        if (w + (size_t)k > lim - 1) break;
        memcpy(tmp + w, in + i, (size_t)k);
        w += (size_t)k; i += (size_t)k;
    }
    while (w && tmp[w - 1] == ' ') w--;
    size_t s = 0;
    while (s < w && tmp[s] == ' ') s++;
    if (s == w) { snprintf(out, cap, "%s", "Device"); return 0; }
    memmove(out, tmp + s, w - s);
    out[w - s] = 0;
    return 1;
}

void devname_default(char *out, size_t cap, char *source, size_t source_cap) {
    char raw[512] = "";
    const char *src = "none";
#ifdef _WIN32
    {   /* the Bluetooth radio's local name: what the user sees in the Bluetooth settings of this PC */
        BLUETOOTH_FIND_RADIO_PARAMS p = { sizeof p };
        HANDLE r = NULL;
        HBLUETOOTH_RADIO_FIND f = BluetoothFindFirstRadio(&p, &r);
        if (f) {
            BLUETOOTH_RADIO_INFO info;
            memset(&info, 0, sizeof info);
            info.dwSize = sizeof info;
            if (BluetoothGetRadioInfo(r, &info) == ERROR_SUCCESS && info.szName[0])
                if (WideCharToMultiByte(CP_UTF8, 0, info.szName, -1, raw, (int)sizeof raw, NULL, NULL) > 0) src = "Bluetooth radio";
            CloseHandle(r);
            BluetoothFindRadioClose(f);
        }
        if (src[0] == 'n') {
            wchar_t w[256];
            DWORD n = 256;
            if (GetComputerNameExW(ComputerNamePhysicalDnsHostname, w, &n) && WideCharToMultiByte(CP_UTF8, 0, w, -1, raw, (int)sizeof raw, NULL, NULL) > 0) src = "computer name";
        }
    }
#elif defined(__ANDROID__)
    {
        char t[512] = "";
        if (plat_android_device_name(t, sizeof t)) {   /* "<source>\n<name>" */
            char *nl = strchr(t, '\n');
            if (nl) { *nl = 0; snprintf(raw, sizeof raw, "%s", nl + 1); static char s[64]; snprintf(s, sizeof s, "%s", t); src = s; }
        }
    }
#else
    if (gethostname(raw, sizeof raw) == 0) src = "host name";
    raw[sizeof raw - 1] = 0;
#endif
    if (!devname_clean(raw, out, cap)) src = "fallback";
    if (source && source_cap) snprintf(source, source_cap, "%s", src);
}
void devname_resolve(const char *typed, char *out, size_t cap, char *source, size_t source_cap) {
    if (typed && typed[0] && devname_clean(typed, out, cap)) {
        if (source && source_cap) snprintf(source, source_cap, "%s", "typed");
        return;
    }
    devname_default(out, cap, source, source_cap);
}
