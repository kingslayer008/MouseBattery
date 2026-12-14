/*
 * MouseBattery - a lightweight taskbar widget that shows a wireless mouse's
 * battery level, read straight from a VXE / ATK / Compx 2.4 GHz receiver.
 *
 * No vendor software, no drivers, no admin rights, no runtime dependencies.
 *
 * Battery protocol (report 0x08 / command 0x04 on the FF02:0002 vendor
 * collection) as documented by the Linux hid-pulsar driver, OpenVXE,
 * vxe-battery-tray, HaloBattery and BatteryHub.
 */

#define WIN32_LEAN_AND_MEAN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <cfgmgr32.h>
#include <hidsdi.h>
#include <hidpi.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <wchar.h>

/* ------------------------------------------------------------------ */
/* Tunables                                                            */
/* ------------------------------------------------------------------ */

#define WIDGET_CLASS      L"MouseBatteryWidget"
#define WIDGET_TITLE      L"Mouse Battery"
#define MUTEX_NAME        L"Local\\MouseBatteryWidget.SingleInstance"
#define REG_BASE          L"Software\\MouseBattery"
#define AUTOSTART_VALUE   L"MouseBattery"
#define DEVICE_LABEL      L"VXE R1 Pro"

#define POLL_MS           60000u   /* normal battery poll            */
#define RETRY_MIN_MS      3000u    /* first retry after a failed read */
#define RETRY_MAX_MS      60000u
#define STALE_AFTER_MS    180000u  /* dim the readout after 3 min     */
#define DOCK_TIMER_MS     1000u

#define WM_APP_UPDATE     (WM_APP + 1)
#define WM_APP_SHOW       (WM_APP + 2)

#define IDM_REFRESH       1
#define IDM_AUTOSTART     2
#define IDM_LOCK          3
#define IDM_EXIT          4

#define ARGB(a, r, g, b) (((DWORD)(a) << 24) | ((DWORD)(r) << 16) | ((DWORD)(g) << 8) | (DWORD)(b))

/* ------------------------------------------------------------------ */
/* State                                                               */
/* ------------------------------------------------------------------ */

typedef struct {
    int ok;          /* last read succeeded                       */
    int level;       /* 0..100, valid when ok or has_level        */
    int charging;
    int mv;
    int connected;   /* receiver reachable                        */
    int linked;      /* 1 = mouse linked to the receiver, 0 = off */
    DWORD tick;      /* GetTickCount() of the last good read      */
    int has_level;   /* any reading ever seen this session        */
} Reading;

static HINSTANCE      g_inst;
static HWND           g_hwnd;
static HWND           g_tip_hwnd;
static int            g_tip_on;
static DWORD          g_tip_age_key;
static DWORD          g_hover_since;
static int            g_hovering;
static HANDLE         g_wake;
static CRITICAL_SECTION g_cs;

static Reading        g_shared;
static Reading        g_view;
static int            g_visible;

static int            g_dpi = 96;
static int            g_w = 0, g_h = 0;
static int            g_x = 0, g_y = 0;
static int            g_theme_light = 0;
static int            g_offset_x = 0;
static int            g_locked = 0;
static int            g_autostart = 1;
static int            g_stale_shown = 0;

static int            g_drag_active = 0;
static int            g_drag_moved = 0;
static POINT          g_drag_origin;
static int            g_drag_start_x = 0;

static UINT           g_taskbar_created_msg;

static wchar_t        g_snapshot_path[MAX_PATH] = { 0 };   /* --snapshot debug mode */

static void tip_hide(void);
static void tip_show(void);
static void place_widget(void);

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static int iscale(int v) {
    return (int)lround((double)v * (double)g_dpi / 96.0);
}

static float fscale(float v) {
    return (float)((double)v * (double)g_dpi / 96.0);
}

static DWORD now_ms(void) { return GetTickCount(); }

static int read_theme_light(void) {
    DWORD v = 0, cb = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER,
                     L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"SystemUsesLightTheme", RRF_RT_REG_DWORD, NULL, &v, &cb) == ERROR_SUCCESS)
        return v ? 1 : 0;
    return 0;
}

static DWORD cfg_get(const wchar_t *name, DWORD def) {
    DWORD v = def, cb = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER, REG_BASE, name, RRF_RT_REG_DWORD,
                     NULL, &v, &cb) == ERROR_SUCCESS)
        return v;
    return def;
}

static void cfg_set(const wchar_t *name, DWORD v) {
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, REG_BASE, 0, NULL, 0,
                        KEY_SET_VALUE, NULL, &k, NULL) == ERROR_SUCCESS) {
        RegSetValueExW(k, name, 0, REG_DWORD, (const BYTE *)&v, sizeof(v));
        RegCloseKey(k);
    }
}

static void apply_autostart(int on) {
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER,
                        L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                        0, NULL, 0, KEY_SET_VALUE, NULL, &k, NULL) != ERROR_SUCCESS)
        return;
    if (on) {
        wchar_t path[MAX_PATH], cmd[MAX_PATH + 8];
        DWORD n = GetModuleFileNameW(NULL, path, MAX_PATH);
        if (n > 0 && n < MAX_PATH) {
            swprintf(cmd, MAX_PATH + 8, L"\"%ls\"", path);
            RegSetValueExW(k, AUTOSTART_VALUE, 0, REG_SZ,
                           (const BYTE *)cmd, (DWORD)((wcslen(cmd) + 1) * sizeof(wchar_t)));
        }
    } else {
        RegDeleteValueW(k, AUTOSTART_VALUE);
    }
    RegCloseKey(k);
}

static void config_load(void) {
    HKEY k;
    int first_run = (RegOpenKeyExW(HKEY_CURRENT_USER, REG_BASE, 0, KEY_READ, &k) != ERROR_SUCCESS);
    if (!first_run) RegCloseKey(k);

    g_offset_x = (int)cfg_get(L"OffsetX", 0);
    g_locked   = (int)cfg_get(L"Locked", 0);
    g_autostart = (int)cfg_get(L"Autostart", 1);

    if (first_run) {
        cfg_set(L"Autostart", 1);
        cfg_set(L"Locked", 0);
        cfg_set(L"OffsetX", 0);
        cfg_set(L"Installed", 1);
    }
    if (g_autostart) apply_autostart(1);   /* self-heal the Run entry */
}

static void config_save(void) {
    cfg_set(L"OffsetX", (DWORD)g_offset_x);
    cfg_set(L"Locked", (DWORD)g_locked);
    cfg_set(L"Autostart", (DWORD)g_autostart);
}

/* ------------------------------------------------------------------ */
/* HID: talk to the Compx receiver                                      */
/* ------------------------------------------------------------------ */

static const GUID k_hid_guid =
    { 0x4D1E55B2, 0xF16F, 0x11CF, { 0x88, 0xCB, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30 } };

/* Receiver/device ids that speak the 17-byte report-0x08 protocol. */
static const struct { unsigned vid, pid; } k_known[] = {
    { 0x3554, 0xF58A }, /* VXE R1 Pro / Pro Max 1K dongle          */
    { 0x3554, 0xF58C }, /* VXE R1 cable                            */
    { 0x3554, 0xF58F }, /* VXE R1 SE+ cable                        */
    { 0x3554, 0xF58E }, /* VXE 1K receiver (Compx variant)         */
    { 0x3554, 0xF507 }, /* VXE R1 / ATK cable                      */
    { 0x3554, 0xF505 }, /* VGN / VXE 4K receiver                   */
    { 0x3554, 0xF506 }, /* VGN / VXE 4K cable                      */
    { 0x373B, 0x1085 }, /* VXE R1 SE+ dongle                       */
    { 0x373B, 0x1273 }, /* VXE R1 Pro Max cable (ATK vid)          */
    { 0x3710, 0x5406 }, /* Pulsar X2 V2 / XS-1 receiver            */
    { 0x3710, 0x3414 }, /* Pulsar X2 V2 cable                      */
    { 0x3710, 0x5402 }, /* Pulsar X2 V3 receiver                   */
    { 0x3710, 0x3402 }, /* Pulsar X2 V3 cable                      */
};

/* Case-insensitive substring test (interface paths vary in case). */
static int contains_ci(const wchar_t *hay, const wchar_t *needle) {
    size_t nl = wcslen(needle);
    if (!nl) return 1;
    for (const wchar_t *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nl && p[i] && towlower(p[i]) == towlower(needle[i])) i++;
        if (i == nl) return 1;
    }
    return 0;
}

static int path_matches(const wchar_t *path) {
    wchar_t key[40];
    for (size_t i = 0; i < sizeof(k_known) / sizeof(k_known[0]); i++) {
        swprintf(key, 40, L"vid_%04X&pid_%04X", k_known[i].vid, k_known[i].pid);
        if (contains_ci(path, key)) return 1;
    }
    return 0;
}

/* Find the 17-byte FF02:0002 vendor collection. Returns a malloc'd path. */
static wchar_t *find_receiver_path(void) {
    ULONG len = 0;
    if (CM_Get_Device_Interface_List_SizeW(&len, (GUID *)&k_hid_guid, NULL, 1) != CR_SUCCESS)
        return NULL;

    wchar_t *list = (wchar_t *)malloc(len * sizeof(wchar_t));
    if (!list) return NULL;
    if (CM_Get_Device_Interface_ListW((GUID *)&k_hid_guid, NULL, list, len, 1) != CR_SUCCESS) {
        free(list);
        return NULL;
    }

    wchar_t *found = NULL;
    for (wchar_t *p = list; *p; p += wcslen(p) + 1) {
        if (!path_matches(p)) continue;

        HANDLE h = CreateFileW(p, GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                               OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) continue;

        HIDP_CAPS caps;
        PHIDP_PREPARSED_DATA pp = NULL;
        int match = 0;
        if (HidD_GetPreparsedData(h, &pp)) {
            if (HidP_GetCaps(pp, &caps) == HIDP_STATUS_SUCCESS)
                match = (caps.UsagePage == 0xFF02 && caps.Usage == 0x0002 &&
                         caps.InputReportByteLength == 17 && caps.OutputReportByteLength == 17);
            HidD_FreePreparsedData(pp);
        }
        CloseHandle(h);
        if (match) {
            found = (wchar_t *)malloc((wcslen(p) + 1) * sizeof(wchar_t));
            if (found) wcscpy(found, p);
            break;
        }
    }
    free(list);
    return found;
}

/* Overlapped read with a timeout; returns bytes read or 0. */
static DWORD read_with_timeout(HANDLE h, void *buf, DWORD len, DWORD timeout_ms) {
    OVERLAPPED ov;
    DWORD got = 0, err;
    ZeroMemory(&ov, sizeof(ov));
    ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!ov.hEvent) return 0;

    if (!ReadFile(h, buf, len, &got, &ov)) {
        err = GetLastError();
        if (err == ERROR_IO_PENDING) {
            if (WaitForSingleObject(ov.hEvent, timeout_ms) == WAIT_OBJECT_0) {
                if (!GetOverlappedResult(h, &ov, &got, FALSE)) got = 0;
            } else {
                CancelIoEx(h, &ov);
                got = 0;
            }
        } else {
            got = 0;
        }
    }
    CloseHandle(ov.hEvent);
    return got;
}

static int write_frame(HANDLE h, const BYTE *buf, DWORD len) {
    OVERLAPPED ov;
    DWORD wrote = 0, err;
    ZeroMemory(&ov, sizeof(ov));
    ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!ov.hEvent) return 0;

    BOOL ok = WriteFile(h, buf, len, &wrote, &ov);
    if (!ok) {
        err = GetLastError();
        if (err == ERROR_IO_PENDING) {
            ok = (WaitForSingleObject(ov.hEvent, 300) == WAIT_OBJECT_0) &&
                 GetOverlappedResult(h, &ov, &wrote, FALSE);
        } else {
            ok = FALSE;
        }
    }
    CloseHandle(ov.hEvent);
    return ok && wrote == len;
}

/* One battery query. Fills *out; returns 1 on a valid reply. */
static int query_battery(int *level, int *charging, int *mv, int *connected, int *linked) {
    *connected = 0;
    wchar_t *path = find_receiver_path();
    if (!path) return 0;

    *connected = 1;    /* the collection exists, even if we cannot open it */

    HANDLE h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    free(path);
    if (h == INVALID_HANDLE_VALUE) return 0;   /* busy (vendor app) or gone */

    BYTE frame[17];
    ZeroMemory(frame, sizeof(frame));
    frame[0] = 0x08;                /* report id            */
    frame[1] = 0x04;                /* battery command      */
    int sum = 0;
    for (int i = 0; i < 16; i++) sum += frame[i];
    frame[16] = (BYTE)((0x55 - sum) & 0xFF);

    /* A sleeping mouse may ignore the first frame; retry a couple of times. */
    int result = 0;
    BYTE reply[17];
    for (int round = 0; round < 3 && !result; round++) {
        if (round) Sleep(120);
        if (!write_frame(h, frame, sizeof(frame))) break;
        Sleep(10);                  /* let the dongle settle */

        for (int attempt = 0; attempt < 2 && !result; attempt++) {
            DWORD got = read_with_timeout(h, reply, sizeof(reply),
                                          attempt == 0 ? 700 : 200);
            if (got != sizeof(reply)) break;

            int rsum = 0;
            for (int i = 0; i < 17; i++) rsum += reply[i];
            if (reply[0] != 0x08 || reply[1] != 0x04 || (rsum & 0xFF) != 0x55)
                continue;           /* stale event report, keep reading */
            if (reply[6] > 100) continue;

            *level = reply[6];
            *charging = reply[7] ? 1 : 0;
            *mv = (reply[8] << 8) | reply[9];
            result = 1;
        }
    }
    if (!result) {
        /* Receiver up but no mouse answering: ask if one is linked (cmd 0x03). */
        ZeroMemory(frame, sizeof(frame));
        frame[0] = 0x08;
        frame[1] = 0x03;
        int lsum = 0;
        for (int i = 0; i < 16; i++) lsum += frame[i];
        frame[16] = (BYTE)((0x55 - lsum) & 0xFF);

        if (write_frame(h, frame, sizeof(frame))) {
            Sleep(10);
            for (int attempt = 0; attempt < 2; attempt++) {
                DWORD got = read_with_timeout(h, reply, sizeof(reply),
                                              attempt == 0 ? 500 : 150);
                if (got != sizeof(reply)) break;
                int rsum = 0;
                for (int i = 0; i < 17; i++) rsum += reply[i];
                if (reply[0] != 0x08 || reply[1] != 0x03 || (rsum & 0xFF) != 0x55)
                    continue;
                *linked = reply[6] ? 1 : 0;
                break;
            }
        }
    }
    CloseHandle(h);
    return result;
}

/* ------------------------------------------------------------------ */
/* Rendering primitives (premultiplied BGRA, software AA)               */
/* ------------------------------------------------------------------ */

static inline void blend_px(uint32_t *dst, int r, int g, int b, int a) {
    if (a <= 0) return;
    if (a > 255) a = 255;
    uint32_t d = *dst;
    int db = (int)(d & 0xFF), dg = (int)((d >> 8) & 0xFF),
        dr = (int)((d >> 16) & 0xFF), da = (int)((d >> 24) & 0xFF);
    int ia = 255 - a;
    db = (b * a + db * ia) / 255;
    dg = (g * a + dg * ia) / 255;
    dr = (r * a + dr * ia) / 255;
    da = a + da * ia / 255;
    *dst = ((uint32_t)da << 24) | ((uint32_t)dr << 16) | ((uint32_t)dg << 8) | (uint32_t)db;
}

/* Signed distance to a rounded box, converted to 1px antialiased coverage. */
static float rr_coverage(float px, float py, float l, float t, float r, float b, float rad) {
    float cx = (l + r) * 0.5f, cy = (t + b) * 0.5f;
    float hw = (r - l) * 0.5f - rad, hh = (b - t) * 0.5f - rad;
    if (hw < 0) hw = 0;
    if (hh < 0) hh = 0;
    float qx = fabsf(px - cx) - hw;
    float qy = fabsf(py - cy) - hh;
    float ax = qx > 0 ? qx : 0, ay = qy > 0 ? qy : 0;
    float d = sqrtf(ax * ax + ay * ay) + fminf(fmaxf(qx, qy), 0.0f) - rad;
    float c = 0.5f - d;
    return c < 0 ? 0.0f : (c > 1 ? 1.0f : c);
}

static void fill_rounded(uint32_t *buf, int bw, int bh,
                         float l, float t, float r, float b, float rad,
                         COLORREF col, int alpha) {
    int cr = GetRValue(col), cg = GetGValue(col), cb = GetBValue(col);
    int x0 = (int)floorf(l - 2), x1 = (int)ceilf(r + 2);
    int y0 = (int)floorf(t - 2), y1 = (int)ceilf(b + 2);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > bw) x1 = bw;
    if (y1 > bh) y1 = bh;
    for (int y = y0; y < y1; y++) {
        for (int x = x0; x < x1; x++) {
            float cov = rr_coverage(x + 0.5f, y + 0.5f, l, t, r, b, rad);
            if (cov <= 0) continue;
            blend_px(&buf[y * bw + x], cr, cg, cb, (int)(alpha * cov + 0.5f));
        }
    }
}

/* Ring: outer shape minus inset shape, for crisp 1px outlines. */
static void stroke_rounded(uint32_t *buf, int bw, int bh,
                           float l, float t, float r, float b, float rad, float inset,
                           COLORREF col, int alpha) {
    int cr = GetRValue(col), cg = GetGValue(col), cb = GetBValue(col);
    int x0 = (int)floorf(l - 2), x1 = (int)ceilf(r + 2);
    int y0 = (int)floorf(t - 2), y1 = (int)ceilf(b + 2);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > bw) x1 = bw;
    if (y1 > bh) y1 = bh;
    float ir = rad - inset;
    if (ir < 0) ir = 0;
    for (int y = y0; y < y1; y++) {
        for (int x = x0; x < x1; x++) {
            float px = x + 0.5f, py = y + 0.5f;
            float outer = rr_coverage(px, py, l, t, r, b, rad);
            if (outer <= 0) continue;
            float inner = rr_coverage(px, py, l + inset, t + inset, r - inset, b - inset, ir);
            float cov = outer - inner;
            if (cov <= 0) continue;
            blend_px(&buf[y * bw + x], cr, cg, cb, (int)(alpha * cov + 0.5f));
        }
    }
}

/* Text: GDI renders a grayscale coverage mask, we composite it ourselves. */
static void draw_text_mask(uint32_t *dst, int dw, int dh,
                           const wchar_t *text, HFONT font,
                           int x, int y, int tw, int th,
                           COLORREF col, int alpha, UINT fmt) {
    if (tw <= 0 || th <= 0) return;
    BITMAPINFO bi;
    ZeroMemory(&bi, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = tw;
    bi.bmiHeader.biHeight = -th;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    HDC screen = GetDC(NULL);
    HDC dc = CreateCompatibleDC(screen);
    void *bits = NULL;
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (bmp && bits) {
        HGDIOBJ oldb = SelectObject(dc, bmp);
        HGDIOBJ oldf = SelectObject(dc, font);
        ZeroMemory(bits, (size_t)tw * th * 4);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255, 255, 255));
        RECT rc = { 0, 0, tw, th };
        DrawTextW(dc, text, -1, &rc, fmt);
        SelectObject(dc, oldf);
        SelectObject(dc, oldb);

        uint32_t *src = (uint32_t *)bits;
        int cr = GetRValue(col), cg = GetGValue(col), cb = GetBValue(col);
        for (int iy = 0; iy < th; iy++) {
            int dy = y + iy;
            if (dy < 0 || dy >= dh) continue;
            for (int ix = 0; ix < tw; ix++) {
                int dx = x + ix;
                if (dx < 0 || dx >= dw) continue;
                int cov = (int)((src[iy * tw + ix] >> 8) & 0xFF);
                if (!cov) continue;
                blend_px(&dst[dy * dw + dx], cr, cg, cb, cov * alpha / 255);
            }
        }
    }
    if (bmp) DeleteObject(bmp);
    DeleteDC(dc);
    ReleaseDC(NULL, screen);
}

static void fill_poly(uint32_t *buf, int bw, int bh,
                      const float *pts, int n, COLORREF col, int alpha) {
    float minx = 1e9f, maxx = -1e9f, miny = 1e9f, maxy = -1e9f;
    for (int i = 0; i < n; i++) {
        minx = fminf(minx, pts[i * 2]);     maxx = fmaxf(maxx, pts[i * 2]);
        miny = fminf(miny, pts[i * 2 + 1]); maxy = fmaxf(maxy, pts[i * 2 + 1]);
    }
    int x0 = (int)floorf(minx), x1 = (int)ceilf(maxx) + 1;
    int y0 = (int)floorf(miny), y1 = (int)ceilf(maxy) + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > bw) x1 = bw;
    if (y1 > bh) y1 = bh;

    int cr = GetRValue(col), cg = GetGValue(col), cb = GetBValue(col);
    for (int y = y0; y < y1; y++) {
        for (int x = x0; x < x1; x++) {
            int hits = 0;
            for (int sy = 0; sy < 3; sy++) {
                for (int sx = 0; sx < 3; sx++) {
                    float px = x + (sx + 0.5f) / 3.0f;
                    float py = y + (sy + 0.5f) / 3.0f;
                    int inside = 0;
                    for (int i = 0, j = n - 1; i < n; j = i++) {
                        float xi = pts[i * 2], yi = pts[i * 2 + 1];
                        float xj = pts[j * 2], yj = pts[j * 2 + 1];
                        if (((yi > py) != (yj > py)) &&
                            (px < (xj - xi) * (py - yi) / (yj - yi) + xi))
                            inside = !inside;
                    }
                    hits += inside;
                }
            }
            if (hits) blend_px(&buf[y * bw + x], cr, cg, cb, alpha * hits / 9);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Geometry / docking                                                  */
/* ------------------------------------------------------------------ */

static int query_dpi(HWND tb) {
    typedef UINT (WINAPI *fn_get_dpi_for_window)(HWND);
    static fn_get_dpi_for_window p = NULL;
    static int tried = 0;
    if (!tried) {
        tried = 1;
        p = (fn_get_dpi_for_window)GetProcAddress(GetModuleHandleW(L"user32.dll"),
                                                  "GetDpiForWindow");
    }
    if (p && tb) {
        UINT d = p(tb);
        if (d >= 72 && d <= 480) return (int)d;
    }
    HDC dc = GetDC(NULL);
    int d = dc ? GetDeviceCaps(dc, LOGPIXELSX) : 96;
    if (dc) ReleaseDC(NULL, dc);
    return (d >= 72 && d <= 480) ? d : 96;
}

static int foreground_is_fullscreen(void) {
    HWND fg = GetForegroundWindow();
    if (!fg || fg == g_hwnd) return 0;
    wchar_t cls[64];
    if (!GetClassNameW(fg, cls, 64)) return 0;
    if (!wcscmp(cls, L"Shell_TrayWnd") || !wcscmp(cls, L"Progman") ||
        !wcscmp(cls, L"WorkerW") || !wcscmp(cls, L"Shell_SecondaryTrayWnd"))
        return 0;

    RECT r;
    if (!GetWindowRect(fg, &r)) return 0;
    HMONITOR mon = MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi;
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) return 0;
    return r.left <= mi.rcMonitor.left && r.top <= mi.rcMonitor.top &&
           r.right >= mi.rcMonitor.right && r.bottom >= mi.rcMonitor.bottom;
}

/* Compute where the widget should sit. 0 = should not be visible. */
static int dock_position(int w, int h, int use_offset, int *ox, int *oy) {
    HWND tb = FindWindowW(L"Shell_TrayWnd", NULL);
    if (!tb || !IsWindowVisible(tb)) return 0;

    RECT r;
    if (!GetWindowRect(tb, &r)) return 0;
    int tw = r.right - r.left, th = r.bottom - r.top;
    if (tw <= 0 || th <= 0) return 0;

    HMONITOR mon = MonitorFromWindow(tb, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi;
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) return 0;

    if (foreground_is_fullscreen()) return 0;

    /* Horizontal taskbar only (Windows 11's normal layout). */
    if (th > tw) return 0;

    /* Auto-hide: the taskbar slides out of the monitor. */
    if (r.top >= mi.rcMonitor.bottom - 2 || r.bottom <= mi.rcMonitor.top + 2) return 0;

    HWND tray = FindWindowExW(tb, NULL, L"TrayNotifyWnd", NULL);
    int anchor;
    if (tray) {
        RECT tr;
        if (GetWindowRect(tray, &tr) && tr.right > tr.left) anchor = tr.left;
        else anchor = r.right - iscale(320);
    } else {
        anchor = r.right - iscale(320);
    }

    int x = anchor - iscale(8) - w;
    if (use_offset) x += g_offset_x;
    int y = r.top + (th - h) / 2;

    int left_limit = r.left + iscale(2);
    int right_limit = r.right - w - iscale(2);
    if (right_limit < left_limit) right_limit = left_limit;
    if (x < left_limit) x = left_limit;
    if (x > right_limit) x = right_limit;
    if (y < r.top) y = r.top;

    *ox = x;
    *oy = y;
    return 1;
}

static void hide_widget(void) {
    tip_hide();
    if (g_visible) {
        ShowWindow(g_hwnd, SW_HIDE);
        g_visible = 0;
    }
}

/* Follow the taskbar while it slides in/out (auto-hide) without polling. */
static HWINEVENTHOOK g_tb_hook = NULL;

static void CALLBACK tb_event_proc(HWINEVENTHOOK hook, DWORD event, HWND hwnd,
                                   LONG id_object, LONG id_child, DWORD thread, DWORD time) {
    (void)hook; (void)event; (void)id_object; (void)id_child; (void)thread; (void)time;
    if (!hwnd) return;
    wchar_t cls[32];
    if (GetClassNameW(hwnd, cls, 32) && !wcscmp(cls, L"Shell_TrayWnd"))
        place_widget();
}

/* Windows 11 dark menus for this process (undocumented uxtheme ordinals,
   guarded so the app still works if a build does not export them). */
static void apply_menu_theme(int dark) {
    HMODULE ux = GetModuleHandleW(L"uxtheme.dll");
    if (!ux) ux = LoadLibraryW(L"uxtheme.dll");
    if (!ux) return;

    typedef int (WINAPI *fn_preferred)(int);
    typedef BOOL (WINAPI *fn_allow)(HWND, BOOL);
    typedef void (WINAPI *fn_flush)(void);

    fn_preferred set_preferred = (fn_preferred)GetProcAddress(ux, (LPCSTR)135);
    fn_allow allow_window = (fn_allow)GetProcAddress(ux, (LPCSTR)133);
    fn_flush flush = (fn_flush)GetProcAddress(ux, (LPCSTR)136);

    if (set_preferred) set_preferred(dark ? 2 : 3);  /* 2 = force dark, 3 = force light */
    if (allow_window && g_hwnd) allow_window(g_hwnd, dark ? TRUE : FALSE);
    if (flush) flush();
}

static void hook_taskbar(void) {
    if (g_tb_hook) {
        UnhookWinEvent(g_tb_hook);
        g_tb_hook = NULL;
    }
    HWND tb = FindWindowW(L"Shell_TrayWnd", NULL);
    if (!tb) return;
    DWORD pid = 0;
    GetWindowThreadProcessId(tb, &pid);
    g_tb_hook = SetWinEventHook(EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE,
                                NULL, tb_event_proc, pid, 0,
                                WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
}

static void place_widget(void) {
    if (!g_w || !g_h) return;
    int x, y;
    if (!dock_position(g_w, g_h, 1, &x, &y)) {
        hide_widget();
        return;
    }
    if (x != g_x || y != g_y) {
        SetWindowPos(g_hwnd, HWND_TOPMOST, x, y, 0, 0,
                     SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        g_x = x;
        g_y = y;
    }
    if (!g_visible) {
        ShowWindow(g_hwnd, SW_SHOWNOACTIVATE);
        g_visible = 1;
    }
}

/* ------------------------------------------------------------------ */
/* Widget rendering                                                    */
/* ------------------------------------------------------------------ */

static HFONT create_font(int px, int weight) {
    const wchar_t *family = (weight >= FW_SEMIBOLD) ? L"Segoe UI Semibold" : L"Segoe UI";
    HFONT f = CreateFontW(-px, 0, 0, 0, weight, FALSE, FALSE, FALSE,
                          DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                          ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, family);
    if (!f)
        f = CreateFontW(-px, 0, 0, 0, weight, FALSE, FALSE, FALSE,
                        DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                        ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    return f;
}

static HFONT create_ui_font(int px) {
    return create_font(px, FW_SEMIBOLD);
}

static COLORREF level_color(int level, int light) {
    if (level < 0) return light ? RGB(110, 110, 110) : RGB(190, 190, 190);
    if (level <= 15) return light ? RGB(198, 40, 46) : RGB(248, 104, 104);
    if (level <= 40) return light ? RGB(158, 100, 10) : RGB(240, 180, 72);
    return light ? RGB(22, 140, 82) : RGB(74, 214, 138);
}

static void age_text(DWORD age_ms, wchar_t *buf, size_t n) {
    DWORD s = age_ms / 1000;
    if (s < 5)            swprintf(buf, n, L"just now");
    else if (s < 60)      swprintf(buf, n, L"%lu s ago", (unsigned long)s);
    else if (s < 3600)    swprintf(buf, n, L"%lu min ago", (unsigned long)(s / 60));
    else                  swprintf(buf, n, L"%lu h %lu min ago",
                                   (unsigned long)(s / 3600), (unsigned long)((s / 60) % 60));
}

static void render_visual(void) {
    HWND tb = FindWindowW(L"Shell_TrayWnd", NULL);
    if (!tb) { hide_widget(); return; }

    RECT tbr;
    if (!GetWindowRect(tb, &tbr)) { hide_widget(); return; }
    int tb_h = tbr.bottom - tbr.top;

    g_dpi = query_dpi(tb);
    int light = g_theme_light;

    wchar_t txt[16];
    int level = g_view.has_level ? g_view.level : -1;
    if (level >= 0) swprintf(txt, 16, L"%d%%", level);
    else            wcscpy(txt, L"--");

    int fpx = iscale(15);
    if (fpx < 9) fpx = 9;

    int h = iscale(30);
    if (h > tb_h - iscale(4)) h = tb_h - iscale(4);
    if (h < iscale(18)) h = iscale(18);
    if (fpx > h - iscale(9)) fpx = h - iscale(9);
    if (fpx < 9) fpx = 9;

    HFONT font = create_ui_font(fpx);

    HDC screen = GetDC(NULL);
    HDC dc = CreateCompatibleDC(screen);
    HGDIOBJ old_font = SelectObject(dc, font);

    SIZE tsz = { 0, 0 };
    GetTextExtentPoint32W(dc, txt, (int)wcslen(txt), &tsz);

    int pad_l = iscale(8), pad_r = iscale(9);
    int body_w = iscale(17), body_h = iscale(9), nub_w = iscale(2), nub_h = iscale(4);
    int gap = iscale(6), bolt_gap = iscale(4), bolt_w = iscale(7), bolt_h = iscale(12);
    int icon_total = body_w + iscale(1) + nub_w;

    int w = pad_l + icon_total + gap + tsz.cx;
    if (g_view.charging && g_view.has_level) w += bolt_gap + bolt_w;
    w += pad_r;

    uint32_t *bits = NULL;
    BITMAPINFO bi;
    ZeroMemory(&bi, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void **)&bits, NULL, 0);
    if (!bmp || !bits) {
        SelectObject(dc, old_font);
        DeleteObject(font);
        DeleteDC(dc);
        ReleaseDC(NULL, screen);
        return;
    }
    HGDIOBJ old_bmp = SelectObject(dc, bmp);
    SelectObject(dc, old_font);

    ZeroMemory(bits, (size_t)w * h * 4);

    COLORREF text_col = light ? RGB(26, 26, 26) : RGB(255, 255, 255);
    int stale = (!g_view.ok && g_view.has_level &&
                 (now_ms() - g_view.tick) > STALE_AFTER_MS);
    int content_alpha = stale ? 110 : 235;

    /* Chip background + hairline */
    COLORREF chip = light ? RGB(0, 0, 0) : RGB(255, 255, 255);
    fill_rounded(bits, w, h, 0.5f, 0.5f, (float)w - 0.5f, (float)h - 0.5f,
                 (float)iscale(7), chip, light ? 14 : 26);
    stroke_rounded(bits, w, h, 0.5f, 0.5f, (float)w - 0.5f, (float)h - 0.5f,
                   (float)iscale(7), 1.0f, chip, light ? 20 : 22);

    /* Battery body */
    float bx = (float)pad_l;
    float by = (h - body_h) / 2.0f;
    float brx = bx + body_w, bry = by + body_h;
    float rad = fscale(2.5f);

    fill_rounded(bits, w, h, bx, by, brx, bry, rad, text_col, 22);
    stroke_rounded(bits, w, h, bx, by, brx, bry, rad, fscale(1.25f), text_col, 150);

    /* Nub */
    float nx = brx + iscale(1);
    float ny = (h - nub_h) / 2.0f;
    fill_rounded(bits, w, h, nx, ny, nx + nub_w, ny + nub_h,
                 fscale(0.8f), text_col, 130);

    /* Fill proportional to charge */
    if (level > 0) {
        float inset = fscale(2.2f);
        float il = bx + inset, it = by + inset, ir = brx - inset, ib = bry - inset;
        float fill_r = il + (ir - il) * (float)level / 100.0f;
        if (fill_r < il + 0.5f) fill_r = il + 0.5f;
        COLORREF lc = level_color(level, light);
        int cr = GetRValue(lc), cg = GetGValue(lc), cb = GetBValue(lc);
        int x0 = (int)floorf(il), x1 = (int)ceilf(fill_r);
        int y0 = (int)floorf(it), y1 = (int)ceilf(ib);
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > w) x1 = w;
        if (y1 > h) y1 = h;
        for (int y = y0; y < y1; y++) {
            for (int x = x0; x < x1; x++) {
                float cov = rr_coverage(x + 0.5f, y + 0.5f, il, it, ir, ib,
                                        fscale(1.5f));
                if (cov <= 0) continue;
                float edge = fill_r - (x + 0.5f);
                if (edge < 1.0f) cov *= (edge < 0 ? 0.0f : edge);
                if (cov <= 0) continue;
                blend_px(&bits[y * w + x], cr, cg, cb, (int)(content_alpha * cov + 0.5f));
            }
        }
    }

    /* Percentage */
    int text_x = pad_l + icon_total + gap;
    draw_text_mask(bits, w, h, txt, font, text_x, 0, tsz.cx, h,
                   text_col, content_alpha,
                   DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_NOPREFIX);

    /* Charging bolt */
    if (g_view.charging && g_view.has_level) {
        float ox = (float)(text_x + tsz.cx + bolt_gap);
        float oy = (h - bolt_h) / 2.0f;
        float p[] = {
            ox + bolt_w * 0.55f, oy + bolt_h * 0.00f,
            ox + bolt_w * 0.05f, oy + bolt_h * 0.60f,
            ox + bolt_w * 0.42f, oy + bolt_h * 0.60f,
            ox + bolt_w * 0.30f, oy + bolt_h * 1.00f,
            ox + bolt_w * 0.95f, oy + bolt_h * 0.38f,
            ox + bolt_w * 0.55f, oy + bolt_h * 0.38f,
        };
        fill_poly(bits, w, h, p, 6, light ? RGB(176, 112, 8) : RGB(255, 199, 77), 245);
    }

    if (g_snapshot_path[0]) {
        /* Debug/QA mode: dump the rendered chip to a .bmp and quit. */
        BITMAPFILEHEADER fh;
        BITMAPINFOHEADER ih;
        ZeroMemory(&fh, sizeof(fh));
        ZeroMemory(&ih, sizeof(ih));
        fh.bfType = 0x4D42;
        fh.bfOffBits = sizeof(fh) + sizeof(ih);
        fh.bfSize = fh.bfOffBits + (DWORD)w * h * 4;
        ih.biSize = sizeof(ih);
        ih.biWidth = w;
        ih.biHeight = h;
        ih.biPlanes = 1;
        ih.biBitCount = 32;
        ih.biCompression = BI_RGB;
        ih.biSizeImage = (DWORD)w * h * 4;
        HANDLE f = CreateFileW(g_snapshot_path, GENERIC_WRITE, 0, NULL,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (f != INVALID_HANDLE_VALUE) {
            DWORD wrote;
            WriteFile(f, &fh, sizeof(fh), &wrote, NULL);
            WriteFile(f, &ih, sizeof(ih), &wrote, NULL);
            for (int yy = h - 1; yy >= 0; yy--)
                WriteFile(f, &bits[(size_t)yy * w], (DWORD)w * 4, &wrote, NULL);
            CloseHandle(f);
        }
        SelectObject(dc, old_bmp);
        DeleteObject(bmp);
        DeleteObject(font);
        DeleteDC(dc);
        ReleaseDC(NULL, screen);
        PostQuitMessage(0);
        return;
    }
    int x, y;
    if (!dock_position(w, h, 1, &x, &y)) {
        SelectObject(dc, old_bmp);
        DeleteObject(bmp);
        DeleteObject(font);
        DeleteDC(dc);
        ReleaseDC(NULL, screen);
        hide_widget();
        return;
    }

    POINT dst = { x, y }, src = { 0, 0 };
    SIZE sz = { w, h };
    BLENDFUNCTION bf = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    UpdateLayeredWindow(g_hwnd, screen, &dst, &sz, dc, &src, 0, &bf, ULW_ALPHA);

    g_w = w;
    g_h = h;
    g_x = x;
    g_y = y;
    ShowWindow(g_hwnd, SW_SHOWNOACTIVATE);
    g_visible = 1;

    SelectObject(dc, old_bmp);
    DeleteObject(bmp);
    DeleteObject(font);
    DeleteDC(dc);
    ReleaseDC(NULL, screen);
}

/* ------------------------------------------------------------------ */
/* Custom tooltip                                                      */
/* ------------------------------------------------------------------ */

static void tip_hide(void) {
    if (g_tip_hwnd && g_tip_on) {
        ShowWindow(g_tip_hwnd, SW_HIDE);
        g_tip_on = 0;
    }
}

static void build_status(wchar_t *l1, size_t n1, wchar_t *l2, size_t n2) {
    if (g_view.has_level)
        swprintf(l1, n1, L"%ls  -  %d%%", DEVICE_LABEL, g_view.level);
    else
        swprintf(l1, n1, L"%ls  -  no reading", DEVICE_LABEL);

    if (g_view.ok) {
        if (g_view.charging)
            swprintf(l2, n2, L"Charging  -  %d.%02d V", g_view.mv / 1000, (g_view.mv % 1000) / 10);
        else
            swprintf(l2, n2, L"On battery  -  %d.%02d V", g_view.mv / 1000, (g_view.mv % 1000) / 10);
    } else if (g_view.has_level) {
        wchar_t age[64];
        age_text(now_ms() - g_view.tick, age, 64);
        swprintf(l2, n2, L"Last reading %ls  -  mouse may be asleep", age);
    } else if (g_view.connected) {
        if (g_view.linked == 0)
            wcscpy(l2, L"Mouse is switched off or out of range  -  turn it on");
        else
            wcscpy(l2, L"Receiver found  -  no reply yet, wiggle the mouse");
    } else {
        wcscpy(l2, L"Receiver not found  -  plug in the 2.4 GHz dongle");
    }
}

static void tip_show(void) {
    if (!g_tip_hwnd || !g_w || !g_h || !g_visible) return;

    wchar_t l1[96], l2[192];
    build_status(l1, 96, l2, 192);
    const wchar_t *l3 = L"Click to refresh  -  drag to move  -  right-click for options";

    int light = g_theme_light;
    int p1 = iscale(13), p2 = iscale(12), p3 = iscale(11);
    if (p1 < 9) p1 = 9;
    if (p2 < 9) p2 = 9;
    if (p3 < 8) p3 = 8;

    HFONT f1 = create_font(p1, FW_SEMIBOLD);
    HFONT f2 = create_font(p2, FW_NORMAL);
    HFONT f3 = create_font(p3, FW_NORMAL);

    HDC screen = GetDC(NULL);
    HDC dc = CreateCompatibleDC(screen);

    SIZE s1 = { 0, 0 }, s2 = { 0, 0 }, s3 = { 0, 0 };
    HGDIOBJ of;
    of = SelectObject(dc, f1); GetTextExtentPoint32W(dc, l1, (int)wcslen(l1), &s1);
    of = SelectObject(dc, f2); GetTextExtentPoint32W(dc, l2, (int)wcslen(l2), &s2);
    of = SelectObject(dc, f3); GetTextExtentPoint32W(dc, l3, (int)wcslen(l3), &s3);
    SelectObject(dc, of);

    int pad = iscale(14), gap = iscale(7);
    int h1 = p1 + iscale(5), h2 = p2 + iscale(4), h3 = p3 + iscale(4);
    int text_w = s1.cx;
    if (s2.cx > text_w) text_w = s2.cx;
    if (s3.cx > text_w) text_w = s3.cx;

    int w = text_w + pad * 2;
    int h = pad + h1 + gap + h2 + gap + h3 + pad;
    int max_w = iscale(620);
    if (w > max_w) w = max_w;

    uint32_t *bits = NULL;
    BITMAPINFO bi;
    ZeroMemory(&bi, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void **)&bits, NULL, 0);
    if (bmp && bits) {
        HGDIOBJ ob = SelectObject(dc, bmp);
        ZeroMemory(bits, (size_t)w * h * 4);

        COLORREF bg = light ? RGB(252, 252, 252) : RGB(30, 30, 33);
        COLORREF bd = light ? RGB(0, 0, 0) : RGB(255, 255, 255);
        COLORREF c1 = light ? RGB(20, 20, 20) : RGB(255, 255, 255);
        COLORREF c2 = light ? RGB(70, 70, 70) : RGB(208, 208, 208);
        COLORREF c3 = light ? RGB(128, 128, 128) : RGB(150, 150, 150);

        fill_rounded(bits, w, h, 0.5f, 0.5f, (float)w - 0.5f, (float)h - 0.5f,
                     (float)iscale(9), bg, 246);
        stroke_rounded(bits, w, h, 0.5f, 0.5f, (float)w - 0.5f, (float)h - 0.5f,
                       (float)iscale(9), 1.0f, bd, light ? 26 : 30);

        int y = pad;
        draw_text_mask(bits, w, h, l1, f1, pad, y, s1.cx, h1, c1, 255,
                       DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_NOPREFIX);
        y += h1 + gap;
        draw_text_mask(bits, w, h, l2, f2, pad, y, s2.cx, h2, c2, 255,
                       DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_NOPREFIX);
        y += h2 + gap;
        draw_text_mask(bits, w, h, l3, f3, pad, y, s3.cx, h3, c3, 255,
                       DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_NOPREFIX);

        HMONITOR mon = MonitorFromPoint((POINT){ g_x, g_y }, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi;
        mi.cbSize = sizeof(mi);
        if (!GetMonitorInfoW(mon, &mi)) {
            mi.rcMonitor.left = 0; mi.rcMonitor.top = 0;
            mi.rcMonitor.right = GetSystemMetrics(SM_CXSCREEN);
            mi.rcMonitor.bottom = GetSystemMetrics(SM_CYSCREEN);
        }

        int x = g_x + g_w - w;
        int ty = g_y - h - iscale(6);
        if (ty < mi.rcMonitor.top + iscale(6))
            ty = g_y + g_h + iscale(6);
        if (x < mi.rcMonitor.left + iscale(6)) x = mi.rcMonitor.left + iscale(6);
        if (x + w > mi.rcMonitor.right - iscale(6)) x = mi.rcMonitor.right - w - iscale(6);

        POINT dst = { x, ty }, src = { 0, 0 };
        SIZE sz = { w, h };
        BLENDFUNCTION bf = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
        UpdateLayeredWindow(g_tip_hwnd, screen, &dst, &sz, dc, &src, 0, &bf, ULW_ALPHA);
        ShowWindow(g_tip_hwnd, SW_SHOWNOACTIVATE);
        g_tip_on = 1;
        g_tip_age_key = g_view.has_level ? (now_ms() - g_view.tick) / 60000 : 0;

        SelectObject(dc, ob);
        DeleteObject(bmp);
    }

    DeleteObject(f1);
    DeleteObject(f2);
    DeleteObject(f3);
    DeleteDC(dc);
    ReleaseDC(NULL, screen);
}

static void refresh_now(void) {
    if (g_wake) SetEvent(g_wake);
}

static void show_menu(void) {
    apply_menu_theme(!g_theme_light);
    KillTimer(g_hwnd, 2);
    tip_hide();
    HMENU m = CreatePopupMenu();
    if (!m) return;

    wchar_t info[128];
    if (g_view.has_level)
        swprintf(info, 128, L"%ls - %d%%", DEVICE_LABEL, g_view.level);
    else
        swprintf(info, 128, L"%ls - no reading", DEVICE_LABEL);

    AppendMenuW(m, MF_STRING | MF_DISABLED, 0, info);
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, IDM_REFRESH, L"Refresh now");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING | (g_autostart ? MF_CHECKED : 0), IDM_AUTOSTART,
                L"Start with Windows");
    AppendMenuW(m, MF_STRING | (g_locked ? MF_CHECKED : 0), IDM_LOCK,
                L"Lock position");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, IDM_EXIT, L"Exit");

    POINT p;
    GetCursorPos(&p);
    SetForegroundWindow(g_hwnd);
    int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY,
                             p.x, p.y, 0, g_hwnd, NULL);
    DestroyMenu(m);
    PostMessageW(g_hwnd, WM_NULL, 0, 0);

    switch (cmd) {
    case IDM_REFRESH:
        refresh_now();
        break;
    case IDM_AUTOSTART:
        g_autostart = !g_autostart;
        apply_autostart(g_autostart);
        config_save();
        break;
    case IDM_LOCK:
        g_locked = !g_locked;
        config_save();
        break;
    case IDM_EXIT:
        DestroyWindow(g_hwnd);
        break;
    }
}

/* ------------------------------------------------------------------ */
/* Battery worker thread                                               */
/* ------------------------------------------------------------------ */

static DWORD WINAPI worker_proc(LPVOID unused) {
    (void)unused;
    DWORD delay = 0;
    int fails = 0;

    for (;;) {
        if (delay) WaitForSingleObject(g_wake, delay);
        else       WaitForSingleObject(g_wake, 0);

        int level = 0, charging = 0, mv = 0, connected = 0, linked = -1;
        int ok = query_battery(&level, &charging, &mv, &connected, &linked);
        DWORD tick = now_ms();

        EnterCriticalSection(&g_cs);
        if (ok) {
            g_shared.ok = 1;
            g_shared.level = level;
            g_shared.charging = charging;
            g_shared.mv = mv;
            g_shared.connected = 1;
            g_shared.linked = 1;
            g_shared.tick = tick;
            g_shared.has_level = 1;
            fails = 0;
            delay = POLL_MS;
        } else {
            g_shared.ok = 0;
            g_shared.connected = connected;
            g_shared.linked = linked;
            fails++;
            if (fails >= 5)
                delay = g_shared.has_level ? RETRY_MAX_MS : 8000u;
            else
                delay = RETRY_MIN_MS << (fails - 1);
            if (delay > RETRY_MAX_MS) delay = RETRY_MAX_MS;
        }
        LeaveCriticalSection(&g_cs);

        PostMessageW(g_hwnd, WM_APP_UPDATE, 0, 0);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Window procedure                                                    */
/* ------------------------------------------------------------------ */

static void on_update(void) {
    Reading r;
    EnterCriticalSection(&g_cs);
    r = g_shared;
    LeaveCriticalSection(&g_cs);

    int stale = (!r.ok && r.has_level && (now_ms() - r.tick) > STALE_AFTER_MS);
    int changed = (r.level != g_view.level) ||
                  (r.ok != g_view.ok) ||
                  (r.charging != g_view.charging) ||
                  (r.has_level != g_view.has_level) ||
                  (r.linked != g_view.linked) ||
                  (r.connected != g_view.connected) ||
                  (stale != g_stale_shown);
    g_view = r;
    g_stale_shown = stale;

    if (changed) render_visual();
    if (g_tip_on) tip_show();
}

/* The taskbar is topmost too; clicking it can raise it over the widget. */
static int covered_by_taskbar(void) {
    if (!g_visible || !g_w || !g_h) return 0;
    POINT p = { g_x + g_w / 2, g_y + g_h / 2 };
    HWND hit = WindowFromPoint(p);
    if (!hit || hit == g_hwnd) return 0;
    HWND tb = FindWindowW(L"Shell_TrayWnd", NULL);
    if (!tb) return 0;
    for (HWND w = hit; w; w = GetParent(w))
        if (w == tb) return 1;
    return 0;
}

static void on_timer(void) {
    if (!g_view.ok && g_view.has_level) {
        int stale = ((now_ms() - g_view.tick) > STALE_AFTER_MS);
        if (!stale && g_stale_shown) {
            g_stale_shown = 0;
            render_visual();
        } else if (stale && !g_stale_shown) {
            g_stale_shown = 1;
            render_visual();
        }
    }

    HWND tb = FindWindowW(L"Shell_TrayWnd", NULL);
    if (tb) {
        int dpi = query_dpi(tb);
        if (dpi != g_dpi) {
            g_dpi = dpi;
            render_visual();
        }
    }

    place_widget();

    if (covered_by_taskbar())
        SetWindowPos(g_hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);

    /* Reliable hover handling: message timing alone can miss the window. */
    {
        POINT p;
        GetCursorPos(&p);
        RECT r = { g_x, g_y, g_x + g_w, g_y + g_h };
        int over = g_visible && !g_drag_active && PtInRect(&r, p);
        if (over) {
            if (!g_hover_since) g_hover_since = now_ms();
            if (g_tip_on) {
                DWORD k = g_view.has_level ? (now_ms() - g_view.tick) / 60000 : 0;
                if (k != g_tip_age_key) tip_show();
            } else if (now_ms() - g_hover_since > 400) {
                tip_show();
            }
        } else {
            g_hover_since = 0;
            if (g_tip_on) tip_hide();
        }
    }
}

static void begin_drag(HWND hwnd) {
    SetCapture(hwnd);
    g_drag_active = 1;
    g_drag_moved = 0;
    GetCursorPos(&g_drag_origin);
    g_drag_start_x = g_x;
}

static void do_drag(void) {
    if (!g_drag_active) return;
    POINT p;
    GetCursorPos(&p);
    int dx = p.x - g_drag_origin.x;
    if (!g_drag_moved) {
        if (dx > -3 && dx < 3) return;
        g_drag_moved = 1;
        if (g_locked) return;
    }
    if (g_locked) return;

    HWND tb = FindWindowW(L"Shell_TrayWnd", NULL);
    RECT r = { 0, 0, 0, 0 };
    if (tb) GetWindowRect(tb, &r);
    int x = g_drag_start_x + dx;
    int lo = r.left + iscale(2), hi = r.right - g_w - iscale(2);
    if (hi < lo) hi = lo;
    if (x < lo) x = lo;
    if (x > hi) x = hi;

    if (x != g_x) {
        SetWindowPos(g_hwnd, HWND_TOPMOST, x, g_y, 0, 0,
                     SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        g_x = x;
    }
}

static void end_drag(void) {
    if (!g_drag_active) return;
    g_drag_active = 0;
    if (GetCapture() == g_hwnd) ReleaseCapture();

    if (!g_drag_moved) {
        refresh_now();          /* a click refreshes the reading */
        return;
    }
    if (g_locked) return;

    int defx = 0, defy = 0;
    if (dock_position(g_w, g_h, 0, &defx, &defy)) {
        g_offset_x = g_x - defx;
        cfg_set(L"OffsetX", (DWORD)g_offset_x);
    }
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (g_taskbar_created_msg && msg == g_taskbar_created_msg) {
        hook_taskbar();
        place_widget();
        return 0;
    }

    switch (msg) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT:
        ValidateRect(hwnd, NULL);
        return 0;

    case WM_TIMER:
        if (wp == 2) {
            KillTimer(hwnd, 2);
            if (g_hovering && !g_drag_active && g_visible) tip_show();
            return 0;
        }
        on_timer();
        return 0;

    case WM_APP_UPDATE:
        on_update();
        return 0;

    case WM_APP_SHOW:
        render_visual();
        place_widget();
        return 0;

    case WM_DISPLAYCHANGE:
    case WM_SETTINGCHANGE: {
        int light = read_theme_light();
        if (light != g_theme_light) {
            g_theme_light = light;
            apply_menu_theme(!light);
            render_visual();
        } else {
            place_widget();
        }
        return 0;
    }

    case WM_DEVICECHANGE:
        refresh_now();
        return TRUE;

    case WM_POWERBROADCAST:
        if (wp == PBT_APMRESUMEAUTOMATIC || wp == PBT_APMRESUMESUSPEND)
            refresh_now();
        return TRUE;

    case WM_LBUTTONDOWN:
        KillTimer(hwnd, 2);
        tip_hide();
        begin_drag(hwnd);
        return 0;

    case WM_MOUSEMOVE: {
        if (!g_hovering) {
            g_hovering = 1;
            TRACKMOUSEEVENT tme;
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = hwnd;
            tme.dwHoverTime = 0;
            TrackMouseEvent(&tme);
            if (!g_drag_active) SetTimer(hwnd, 2, 450, NULL);
        }
        do_drag();
        return 0;
    }

    case WM_MOUSELEAVE:
        g_hovering = 0;
        g_hover_since = 0;
        KillTimer(hwnd, 2);
        tip_hide();
        return 0;

    case WM_LBUTTONUP:
        end_drag();
        return 0;

    case WM_CAPTURECHANGED:
        if ((HWND)lp != hwnd) g_drag_active = 0;
        return 0;

    case WM_RBUTTONUP:
        show_menu();
        return 0;

    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

/* ------------------------------------------------------------------ */
/* Entry point                                                         */
/* ------------------------------------------------------------------ */

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmdline, int show) {
    (void)prev;
    (void)cmdline;
    (void)show;

    g_inst = inst;

    /* Per-monitor DPI awareness v2, before any window exists. */
    {
        typedef BOOL (WINAPI *fn_set_ctx)(HANDLE);
        HMODULE u32 = GetModuleHandleW(L"user32.dll");
        fn_set_ctx set_ctx = (fn_set_ctx)(u32 ? GetProcAddress(u32, "SetProcessDpiAwarenessContext") : NULL);
        if (set_ctx) set_ctx((HANDLE)-4);
        else SetProcessDPIAware();
    }

    /* Developer mode: MouseBattery.exe --snapshot 45 [--charging] out.bmp */
    int snap_level = -1, snap_charging = 0;
    {
        int argc = 0;
        wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        if (argv) {
            for (int i = 1; i < argc; i++) {
                if (!wcscmp(argv[i], L"--snapshot")) {
                    wcscpy(g_snapshot_path, L"snapshot.bmp");
                    if (i + 1 < argc && argv[i + 1][0] != L'-')
                        snap_level = _wtoi(argv[++i]);
                } else if (!wcscmp(argv[i], L"--charging")) {
                    snap_charging = 1;
                } else if (i == argc - 1 && wcschr(argv[i], L'.')) {
                    wcscpy(g_snapshot_path, argv[i]);
                }
            }
            LocalFree(argv);
        }
    }
    if (g_snapshot_path[0]) {
        g_theme_light = read_theme_light();
        g_view.has_level = 1;
        g_view.ok = 1;
        g_view.connected = 1;
        g_view.level = snap_level;
        g_view.charging = snap_charging;
        g_view.mv = 3830;
        g_view.tick = now_ms();
        render_visual();
        return 0;
    }

    HANDLE mutex = CreateMutexW(NULL, TRUE, MUTEX_NAME);
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND existing = FindWindowW(WIDGET_CLASS, NULL);
        if (existing) PostMessageW(existing, WM_APP_SHOW, 0, 0);
        CloseHandle(mutex);
        return 0;
    }

    InitializeCriticalSection(&g_cs);
    g_shared.linked = -1;
    g_view.linked = -1;
    config_load();
    g_theme_light = read_theme_light();
    g_taskbar_created_msg = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(NULL, IDC_HAND);
    wc.lpszClassName = WIDGET_CLASS;
    wc.lpszMenuName = NULL;
    wc.hbrBackground = NULL;
    wc.style = 0;
    if (!RegisterClassExW(&wc)) return 1;

    g_hwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        WIDGET_CLASS, WIDGET_TITLE, WS_POPUP,
        0, 0, 10, 10, NULL, NULL, inst, NULL);
    if (!g_hwnd) return 1;

    /* Custom layered tooltip window (click-through). */
    {
        WNDCLASSEXW tc;
        ZeroMemory(&tc, sizeof(tc));
        tc.cbSize = sizeof(tc);
        tc.lpfnWndProc = DefWindowProcW;
        tc.hInstance = inst;
        tc.lpszClassName = L"MouseBatteryTipW";
        RegisterClassExW(&tc);
        g_tip_hwnd = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW |
            WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
            L"MouseBatteryTipW", L"", WS_POPUP, 0, 0, 10, 10, NULL, NULL, inst, NULL);
    }

    render_visual();
    place_widget();
    SetTimer(g_hwnd, 1, DOCK_TIMER_MS, NULL);
    hook_taskbar();

    g_wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (g_wake) {
        CreateThread(NULL, 0, worker_proc, NULL, 0, NULL);
    }

    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }

    if (mutex) CloseHandle(mutex);
    return 0;
}
