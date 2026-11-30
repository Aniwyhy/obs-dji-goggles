/*
 * Goggles Stream for Windows: mirrors a display to DJI Goggles 2 / Integra
 * over USB. DXGI Desktop Duplication captures the display, the cursor is
 * drawn in with GDI, app/common/convert.c scales to 1920x1080 NV12, and
 * app/common/stream.c encodes and sends it.
 */
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00 /* Windows 10: GetDpiForWindow, per-monitor DPI */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <initguid.h>
#include <commctrl.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <mmsystem.h>
#include <shellapi.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "convert.h"
#include "stream.h"

#define APP_NAME L"Goggles Stream"
#define REG_KEY L"Software\\GogglesStream"
#define OUT_W 1920
#define OUT_H 1080

enum {
	ID_TITLE = 100,
	ID_SUBTITLE,
	ID_LBL_DISPLAY,
	ID_LBL_BITRATE,
	ID_LBL_FPS,
	ID_DISPLAY,
	ID_BITRATE,
	ID_FPS,
	ID_DOT,
	ID_STATUS,
	ID_DETAIL,
	ID_STATS,
	ID_START,
	ID_HELP,
	TIMER_STATUS = 1,
};

static const int BITRATES[] = {8, 12, 16, 20};
static const int FPS_LIST[] = {60, 90, 100};

/* ======================================================================== */
/* Displays                                                                  */
/* ======================================================================== */

typedef struct output_info {
	wchar_t device[32]; /* \\.\DISPLAY1 */
	wchar_t label[200];
	RECT rect;
} output_info;

static output_info g_outputs[16];
static int g_noutputs;

static void enum_outputs(void)
{
	g_noutputs = 0;
	IDXGIFactory1 *factory = NULL;
	if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&factory)))
		return;
	IDXGIAdapter1 *adapter;
	for (UINT a = 0; IDXGIFactory1_EnumAdapters1(factory, a, &adapter) != DXGI_ERROR_NOT_FOUND; a++) {
		IDXGIOutput *output;
		for (UINT o = 0; IDXGIAdapter1_EnumOutputs(adapter, o, &output) != DXGI_ERROR_NOT_FOUND; o++) {
			DXGI_OUTPUT_DESC desc;
			if (SUCCEEDED(IDXGIOutput_GetDesc(output, &desc)) && desc.AttachedToDesktop &&
			    g_noutputs < (int)(sizeof(g_outputs) / sizeof(*g_outputs))) {
				output_info *oi = &g_outputs[g_noutputs++];
				wcsncpy(oi->device, desc.DeviceName, 31);
				oi->device[31] = 0;
				oi->rect = desc.DesktopCoordinates;
				DISPLAY_DEVICEW dd = {.cb = sizeof(dd)};
				const wchar_t *name = L"Display";
				if (EnumDisplayDevicesW(desc.DeviceName, 0, &dd, 0) && dd.DeviceString[0])
					name = dd.DeviceString;
				_snwprintf(oi->label, 199, L"%d: %ls (%ld\u00d7%ld)%ls", g_noutputs, name,
					   oi->rect.right - oi->rect.left, oi->rect.bottom - oi->rect.top,
					   (oi->rect.left == 0 && oi->rect.top == 0) ? L" \u2013 main" : L"");
				oi->label[199] = 0;
			}
			IDXGIOutput_Release(output);
		}
		IDXGIAdapter1_Release(adapter);
	}
	IDXGIFactory1_Release(factory);
}

/* ======================================================================== */
/* Capture                                                                   */
/* ======================================================================== */

typedef struct capture {
	HANDLE thread;
	volatile LONG stop;
	wchar_t device[32];
	stream_t *engine;
	int fps;
	CRITICAL_SECTION lock;
	wchar_t error[200];
} capture;

static void cap_error(capture *c, const wchar_t *fmt, ...)
{
	EnterCriticalSection(&c->lock);
	va_list ap;
	va_start(ap, fmt);
	_vsnwprintf(c->error, 199, fmt, ap);
	c->error[199] = 0;
	va_end(ap);
	LeaveCriticalSection(&c->lock);
}

typedef struct dup_state {
	ID3D11Device *dev;
	ID3D11DeviceContext *ctx;
	IDXGIOutputDuplication *dupl;
	ID3D11Texture2D *staging;
	RECT rect;
	int w, h;
} dup_state;

static void dup_close(dup_state *d)
{
	if (d->staging)
		ID3D11Texture2D_Release(d->staging);
	if (d->dupl)
		IDXGIOutputDuplication_Release(d->dupl);
	if (d->ctx)
		ID3D11DeviceContext_Release(d->ctx);
	if (d->dev)
		ID3D11Device_Release(d->dev);
	memset(d, 0, sizeof(*d));
}

static bool dup_open(capture *c, dup_state *d)
{
	IDXGIFactory1 *factory = NULL;
	if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&factory)))
		return false;
	HRESULT hr = E_FAIL;
	IDXGIAdapter1 *adapter;
	bool found = false;
	for (UINT a = 0; !found && IDXGIFactory1_EnumAdapters1(factory, a, &adapter) != DXGI_ERROR_NOT_FOUND; a++) {
		IDXGIOutput *output;
		for (UINT o = 0; !found && IDXGIAdapter1_EnumOutputs(adapter, o, &output) != DXGI_ERROR_NOT_FOUND;
		     o++) {
			DXGI_OUTPUT_DESC desc;
			if (SUCCEEDED(IDXGIOutput_GetDesc(output, &desc)) && !wcscmp(desc.DeviceName, c->device)) {
				found = true;
				d->rect = desc.DesktopCoordinates;
				hr = D3D11CreateDevice((IDXGIAdapter *)adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, NULL, 0,
						       D3D11_SDK_VERSION, &d->dev, NULL, &d->ctx);
				IDXGIOutput1 *out1 = NULL;
				if (SUCCEEDED(hr))
					hr = IDXGIOutput_QueryInterface(output, &IID_IDXGIOutput1, (void **)&out1);
				if (SUCCEEDED(hr)) {
					hr = IDXGIOutput1_DuplicateOutput(out1, (IUnknown *)d->dev, &d->dupl);
					IDXGIOutput1_Release(out1);
				}
			}
			IDXGIOutput_Release(output);
		}
		IDXGIAdapter1_Release(adapter);
	}
	IDXGIFactory1_Release(factory);

	if (!found) {
		cap_error(c, L"The selected display is not connected.");
		return false;
	}
	if (FAILED(hr)) {
		if (hr == E_ACCESSDENIED)
			cap_error(c, L"Screen capture is paused (secure desktop or UAC prompt).");
		else if (hr == DXGI_ERROR_NOT_CURRENTLY_AVAILABLE)
			cap_error(c, L"Too many apps are capturing this display.");
		else
			cap_error(c, L"Screen capture failed (0x%08lX).", (unsigned long)hr);
		dup_close(d);
		return false;
	}
	cap_error(c, L"");
	return true;
}

/* Copy a new desktop frame into the CPU-side desktop buffer. */
static bool dup_copy(dup_state *d, IDXGIResource *res, uint8_t **desk, size_t *desk_cap)
{
	ID3D11Texture2D *tex = NULL;
	if (FAILED(IDXGIResource_QueryInterface(res, &IID_ID3D11Texture2D, (void **)&tex)))
		return false;
	D3D11_TEXTURE2D_DESC td;
	ID3D11Texture2D_GetDesc(tex, &td);
	if (!d->staging || d->w != (int)td.Width || d->h != (int)td.Height) {
		if (d->staging)
			ID3D11Texture2D_Release(d->staging);
		d->staging = NULL;
		D3D11_TEXTURE2D_DESC sd = td;
		sd.Usage = D3D11_USAGE_STAGING;
		sd.BindFlags = 0;
		sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		sd.MiscFlags = 0;
		sd.MipLevels = 1;
		sd.ArraySize = 1;
		if (FAILED(ID3D11Device_CreateTexture2D(d->dev, &sd, NULL, &d->staging))) {
			ID3D11Texture2D_Release(tex);
			return false;
		}
		d->w = (int)td.Width;
		d->h = (int)td.Height;
	}
	ID3D11DeviceContext_CopyResource(d->ctx, (ID3D11Resource *)d->staging, (ID3D11Resource *)tex);
	ID3D11Texture2D_Release(tex);

	size_t need = (size_t)d->w * d->h * 4;
	if (need > *desk_cap) {
		uint8_t *n = realloc(*desk, need);
		if (!n)
			return false;
		*desk = n;
		*desk_cap = need;
	}
	D3D11_MAPPED_SUBRESOURCE m;
	if (FAILED(ID3D11DeviceContext_Map(d->ctx, (ID3D11Resource *)d->staging, 0, D3D11_MAP_READ, 0, &m)))
		return false;
	for (int y = 0; y < d->h; y++)
		memcpy(*desk + (size_t)y * d->w * 4, (const uint8_t *)m.pData + (size_t)y * m.RowPitch, (size_t)d->w * 4);
	ID3D11DeviceContext_Unmap(d->ctx, (ID3D11Resource *)d->staging, 0);
	return true;
}

static DWORD WINAPI capture_main(LPVOID arg)
{
	capture *c = arg;
	CoInitializeEx(NULL, COINIT_MULTITHREADED);
	converter *conv = converter_create(OUT_W, OUT_H);
	dup_state d = {0};
	uint8_t *desk = NULL;
	size_t desk_cap = 0;
	int desk_w = 0, desk_h = 0;

	HDC screen = GetDC(NULL);
	HDC mem = CreateCompatibleDC(screen);
	ReleaseDC(NULL, screen);
	HBITMAP dib = NULL;
	uint8_t *bits = NULL;
	int dib_w = 0, dib_h = 0;

	LARGE_INTEGER freq, now;
	QueryPerformanceFrequency(&freq);
	const LONGLONG period = freq.QuadPart / c->fps;
	QueryPerformanceCounter(&now);
	LONGLONG next = now.QuadPart;

	bool dirty = false;
	POINT last_pos = {-1, -1};
	HCURSOR last_cursor = NULL;

	while (!InterlockedCompareExchange(&c->stop, 0, 0)) {
		if (!d.dupl && !dup_open(c, &d)) {
			Sleep(500);
			continue;
		}

		QueryPerformanceCounter(&now);
		LONGLONG wait_ticks = next - now.QuadPart;
		UINT timeout = wait_ticks > 0 ? (UINT)(wait_ticks * 1000 / freq.QuadPart) : 0;

		DXGI_OUTDUPL_FRAME_INFO fi;
		IDXGIResource *res = NULL;
		HRESULT hr = IDXGIOutputDuplication_AcquireNextFrame(d.dupl, timeout, &fi, &res);
		if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_INVALID_CALL || (FAILED(hr) && hr != DXGI_ERROR_WAIT_TIMEOUT)) {
			dup_close(&d); /* mode change, UAC, display unplugged: reopen */
			Sleep(100);
			continue;
		}
		if (SUCCEEDED(hr)) {
			if (fi.LastPresentTime.QuadPart && dup_copy(&d, res, &desk, &desk_cap)) {
				desk_w = d.w;
				desk_h = d.h;
				dirty = true;
			}
			IDXGIResource_Release(res);
			IDXGIOutputDuplication_ReleaseFrame(d.dupl);
		}

		QueryPerformanceCounter(&now);
		if (now.QuadPart < next)
			continue;
		next += period;
		if (now.QuadPart - next > 4 * period)
			next = now.QuadPart + period;

		CURSORINFO ci = {.cbSize = sizeof(ci)};
		bool cursor = GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING);
		if (cursor && (ci.ptScreenPos.x != last_pos.x || ci.ptScreenPos.y != last_pos.y ||
			       ci.hCursor != last_cursor))
			dirty = true;
		if (!cursor && last_cursor)
			dirty = true;
		if (!dirty || !desk_w)
			continue;
		last_pos = ci.ptScreenPos;
		last_cursor = cursor ? ci.hCursor : NULL;
		dirty = false;

		/* compose desktop + cursor in a DIB, then scale/convert */
		if (!dib || dib_w != desk_w || dib_h != desk_h) {
			if (dib)
				DeleteObject(dib);
			BITMAPINFO bi = {0};
			bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
			bi.bmiHeader.biWidth = desk_w;
			bi.bmiHeader.biHeight = -desk_h; /* top-down */
			bi.bmiHeader.biPlanes = 1;
			bi.bmiHeader.biBitCount = 32;
			bi.bmiHeader.biCompression = BI_RGB;
			dib = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, (void **)&bits, NULL, 0);
			if (!dib)
				continue;
			SelectObject(mem, dib);
			dib_w = desk_w;
			dib_h = desk_h;
		}
		GdiFlush();
		memcpy(bits, desk, (size_t)desk_w * desk_h * 4);
		if (cursor) {
			ICONINFO ii;
			if (GetIconInfo(ci.hCursor, &ii)) {
				int x = ci.ptScreenPos.x - d.rect.left - (int)ii.xHotspot;
				int y = ci.ptScreenPos.y - d.rect.top - (int)ii.yHotspot;
				DrawIconEx(mem, x, y, ci.hCursor, 0, 0, 0, NULL, DI_NORMAL);
				if (ii.hbmMask)
					DeleteObject(ii.hbmMask);
				if (ii.hbmColor)
					DeleteObject(ii.hbmColor);
			}
		}
		GdiFlush();

		const uint8_t *yp, *uvp;
		converter_run(conv, bits, desk_w, desk_h, (size_t)desk_w * 4, &yp, &uvp);
		stream_put_nv12(c->engine, yp, OUT_W, uvp, OUT_W);
	}

	dup_close(&d);
	if (dib)
		DeleteObject(dib);
	DeleteDC(mem);
	free(desk);
	converter_destroy(conv);
	CoUninitialize();
	return 0;
}

static capture *capture_start(const wchar_t *device, stream_t *engine, int fps)
{
	capture *c = calloc(1, sizeof(*c));
	if (!c)
		return NULL;
	wcsncpy(c->device, device, 31);
	c->engine = engine;
	c->fps = fps;
	InitializeCriticalSection(&c->lock);
	c->thread = CreateThread(NULL, 0, capture_main, c, 0, NULL);
	if (!c->thread) {
		DeleteCriticalSection(&c->lock);
		free(c);
		return NULL;
	}
	SetThreadPriority(c->thread, THREAD_PRIORITY_ABOVE_NORMAL);
	return c;
}

static void capture_stop(capture *c)
{
	if (!c)
		return;
	InterlockedExchange(&c->stop, 1);
	WaitForSingleObject(c->thread, INFINITE);
	CloseHandle(c->thread);
	DeleteCriticalSection(&c->lock);
	free(c);
}

/* ======================================================================== */
/* Settings                                                                  */
/* ======================================================================== */

static DWORD reg_get_dword(const wchar_t *name, DWORD def)
{
	DWORD v, size = sizeof(v);
	if (RegGetValueW(HKEY_CURRENT_USER, REG_KEY, name, RRF_RT_REG_DWORD, NULL, &v, &size) == ERROR_SUCCESS)
		return v;
	return def;
}

static void reg_get_string(const wchar_t *name, wchar_t *out, DWORD cch)
{
	DWORD size = cch * sizeof(wchar_t);
	out[0] = 0;
	if (RegGetValueW(HKEY_CURRENT_USER, REG_KEY, name, RRF_RT_REG_SZ, NULL, out, &size) != ERROR_SUCCESS)
		out[0] = 0;
}

static void reg_set(const wchar_t *name, DWORD type, const void *data, DWORD size)
{
	HKEY k;
	if (RegCreateKeyExW(HKEY_CURRENT_USER, REG_KEY, 0, NULL, 0, KEY_SET_VALUE, NULL, &k, NULL) == ERROR_SUCCESS) {
		RegSetValueExW(k, name, 0, type, data, size);
		RegCloseKey(k);
	}
}

/* ======================================================================== */
/* UI                                                                        */
/* ======================================================================== */

static HWND g_hwnd;
static HFONT g_font, g_font_bold, g_font_title, g_font_small;
static HBRUSH g_bg;
static UINT g_dpi = 96;
static stream_t *g_engine;
static capture *g_capture;
static COLORREF g_dot_color = RGB(160, 160, 160);
static bool g_demo; /* --demo-streaming: fake "streaming" status (screenshots) */
static bool g_dji_driver; /* System32\\libusb0_device.dll, from DJI Assistant 2 */

static bool dji_driver_installed(void)
{
	wchar_t path[MAX_PATH];
	UINT n = GetSystemDirectoryW(path, MAX_PATH);
	if (!n || n + 24 >= MAX_PATH)
		return false;
	wcscat(path, L"\\libusb0_device.dll");
	return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

static int S(int v)
{
	return MulDiv(v, (int)g_dpi, 96);
}

static HFONT make_font(int pt, int weight)
{
	return CreateFontW(-MulDiv(pt, (int)g_dpi, 72), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
			   OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
}

static void make_fonts(void)
{
	HFONT old[] = {g_font, g_font_bold, g_font_title, g_font_small};
	g_font = make_font(9, FW_NORMAL);
	g_font_bold = make_font(10, FW_SEMIBOLD);
	g_font_title = make_font(15, FW_SEMIBOLD);
	g_font_small = make_font(8, FW_NORMAL);
	for (size_t i = 0; i < sizeof(old) / sizeof(*old); i++)
		if (old[i])
			DeleteObject(old[i]);
}

static HWND item(int id)
{
	return GetDlgItem(g_hwnd, id);
}

static void set_font(int id, HFONT f)
{
	SendMessageW(item(id), WM_SETFONT, (WPARAM)f, TRUE);
}

static void layout(void)
{
	const int m = S(24), w = S(460) - 2 * m, lw = S(80), gap = S(12), row = S(30);
	int y = S(18);
	MoveWindow(item(ID_TITLE), m, y, w, S(30), TRUE);
	y += S(32);
	MoveWindow(item(ID_SUBTITLE), m, y, w, S(18), TRUE);
	y += S(32);
	const int ids[3][2] = {{ID_LBL_DISPLAY, ID_DISPLAY}, {ID_LBL_BITRATE, ID_BITRATE}, {ID_LBL_FPS, ID_FPS}};
	for (int i = 0; i < 3; i++) {
		MoveWindow(item(ids[i][0]), m, y + S(4), lw, S(20), TRUE);
		MoveWindow(item(ids[i][1]), m + lw + gap, y, w - lw - gap, S(300), TRUE);
		y += row + S(4);
	}
	y += S(8);
	MoveWindow(item(ID_DOT), m + S(4), y + S(6), S(10), S(10), TRUE);
	MoveWindow(item(ID_STATUS), m + S(22), y, w - S(22), S(22), TRUE);
	y += S(24);
	MoveWindow(item(ID_DETAIL), m + S(22), y, w - S(22), S(18), TRUE);
	y += S(20);
	MoveWindow(item(ID_STATS), m + S(22), y, w - S(22), S(16), TRUE);
	y += S(30);
	MoveWindow(item(ID_START), m + w - S(150), y, S(150), S(32), TRUE);
	y += S(44);
	MoveWindow(item(ID_HELP), m, y, w, S(52), TRUE); /* up to 3 lines */
	y += S(60);

	set_font(ID_TITLE, g_font_title);
	set_font(ID_STATUS, g_font_bold);
	set_font(ID_STATS, g_font_small);
	set_font(ID_HELP, g_font_small);
	int normal[] = {ID_SUBTITLE, ID_LBL_DISPLAY, ID_LBL_BITRATE, ID_LBL_FPS, ID_DISPLAY,
			ID_BITRATE,  ID_FPS,         ID_DETAIL,      ID_START};
	for (size_t i = 0; i < sizeof(normal) / sizeof(*normal); i++)
		set_font(normal[i], g_font);

	RECT rc = {0, 0, S(460), y};
	AdjustWindowRectExForDpi(&rc, (DWORD)GetWindowLongPtrW(g_hwnd, GWL_STYLE), FALSE, 0, g_dpi);
	SetWindowPos(g_hwnd, NULL, 0, 0, rc.right - rc.left, rc.bottom - rc.top, SWP_NOMOVE | SWP_NOZORDER);
}

static void fill_displays(void)
{
	wchar_t want[32];
	int cur = (int)SendMessageW(item(ID_DISPLAY), CB_GETCURSEL, 0, 0);
	if (cur >= 0 && cur < g_noutputs)
		wcscpy(want, g_outputs[cur].device);
	else
		reg_get_string(L"Display", want, 32);
	enum_outputs();
	SendMessageW(item(ID_DISPLAY), CB_RESETCONTENT, 0, 0);
	int sel = 0;
	for (int i = 0; i < g_noutputs; i++) {
		SendMessageW(item(ID_DISPLAY), CB_ADDSTRING, 0, (LPARAM)g_outputs[i].label);
		if (!wcscmp(g_outputs[i].device, want))
			sel = i;
	}
	SendMessageW(item(ID_DISPLAY), CB_SETCURSEL, sel, 0);
}

static void set_text(int id, const wchar_t *text)
{
	wchar_t cur[300];
	GetWindowTextW(item(id), cur, 300);
	if (wcscmp(cur, text))
		SetWindowTextW(item(id), text);
}

static void update_status(void)
{
	bool running = g_engine != NULL || g_demo;
	set_text(ID_START, running ? L"Stop Streaming" : L"Start Streaming");
	EnableWindow(item(ID_DISPLAY), !running);
	EnableWindow(item(ID_BITRATE), !running);
	EnableWindow(item(ID_FPS), !running);

	COLORREF color = RGB(170, 170, 170);
	const wchar_t *status = L"Not streaming";
	wchar_t detail[300] = L"Choose a display and press Start Streaming.";
	wchar_t stats[200] = L"";
	if (running) {
		stream_stats st;
		if (g_demo) {
			memset(&st, 0, sizeof(st));
			st.status = GOGGLES_STREAMING;
			strcpy(st.detail, "DJI Goggles 2 (E3T ZV900 AC)");
			st.fps = 60;
			st.mbps = 9.8;
		} else {
			stream_get_stats(g_engine, &st);
		}
		switch (st.status) {
		case GOGGLES_STOPPED:
		case GOGGLES_SEARCHING:
			color = RGB(150, 150, 150);
			status = L"Waiting for goggles";
			wcscpy(detail, g_dji_driver ? L"Connect them with a USB-A to USB-C data cable."
						    : L"DJI USB driver missing: install DJI Assistant 2 (Consumer "
						      L"Drones Series) once.");
			break;
		case GOGGLES_CONNECTING:
			color = RGB(230, 180, 0);
			status = L"Connecting\u2026";
			wcscpy(detail, L"Talking to the goggles.");
			break;
		case GOGGLES_WAITING_VF:
			color = RGB(240, 130, 0);
			status = L"Open DJI Virtual Flight";
			wcscpy(detail, L"On the goggles: More \u2192 DJI Virtual Flight.");
			break;
		case GOGGLES_STREAMING:
			color = RGB(40, 170, 70);
			status = L"Streaming";
			if (st.detail[0])
				MultiByteToWideChar(CP_UTF8, 0, st.detail, -1, detail, 300);
			else
				wcscpy(detail, L"Goggles connected.");
			_snwprintf(stats, 199, L"%.0f fps \u00b7 %.1f Mbit/s \u00b7 %llu frames dropped", st.fps,
				   st.mbps, (unsigned long long)st.frames_dropped);
			stats[199] = 0;
			break;
		}
		if (g_capture) {
			EnterCriticalSection(&g_capture->lock);
			if (g_capture->error[0])
				wcscpy(detail, g_capture->error);
			LeaveCriticalSection(&g_capture->lock);
		}
	}
	set_text(ID_STATUS, status);
	set_text(ID_DETAIL, detail);
	set_text(ID_STATS, stats);
	if (color != g_dot_color) {
		g_dot_color = color;
		InvalidateRect(item(ID_DOT), NULL, TRUE);
	}
}

static void engine_log(goggles_log_level level, const char *msg, void *userdata)
{
	(void)userdata;
	if (level > GOGGLES_LOG_INFO)
		return;
	char line[600];
	_snprintf(line, sizeof(line) - 1, "[goggles] %s\n", msg);
	line[sizeof(line) - 1] = 0;
	OutputDebugStringA(line);
}

static void stop_streaming(void)
{
	KillTimer(g_hwnd, TIMER_STATUS);
	capture_stop(g_capture);
	g_capture = NULL;
	if (g_engine) {
		stream_stop(g_engine);
		g_engine = NULL;
		timeEndPeriod(1);
		SetThreadExecutionState(ES_CONTINUOUS);
	}
}

static void start_streaming(void)
{
	int di = (int)SendMessageW(item(ID_DISPLAY), CB_GETCURSEL, 0, 0);
	int bi = (int)SendMessageW(item(ID_BITRATE), CB_GETCURSEL, 0, 0);
	int fi = (int)SendMessageW(item(ID_FPS), CB_GETCURSEL, 0, 0);
	if (di < 0 || di >= g_noutputs) {
		MessageBoxW(g_hwnd, L"No display selected.", APP_NAME, MB_ICONWARNING);
		return;
	}
	DWORD mbps = (DWORD)BITRATES[bi < 0 ? 2 : bi], fps = (DWORD)FPS_LIST[fi < 0 ? 0 : fi];
	reg_set(L"BitrateMbps", REG_DWORD, &mbps, sizeof(mbps));
	reg_set(L"Fps", REG_DWORD, &fps, sizeof(fps));
	reg_set(L"Display", REG_SZ, g_outputs[di].device, (DWORD)((wcslen(g_outputs[di].device) + 1) * sizeof(wchar_t)));

	stream_config cfg = {
		.width = OUT_W,
		.height = OUT_H,
		.fps = (int)fps,
		.bitrate_kbps = (int)mbps * 1000,
		.log = engine_log,
	};
	g_engine = stream_start(&cfg);
	if (!g_engine) {
		MessageBoxW(g_hwnd, L"The video encoder or USB access could not be initialised.", APP_NAME,
			    MB_ICONERROR);
		return;
	}
	timeBeginPeriod(1);
	SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED);
	g_capture = capture_start(g_outputs[di].device, g_engine, (int)fps);
	if (!g_capture) {
		stop_streaming();
		MessageBoxW(g_hwnd, L"Could not start screen capture.", APP_NAME, MB_ICONERROR);
		return;
	}
	SetTimer(g_hwnd, TIMER_STATUS, 500, NULL);
}

static HWND add(const wchar_t *cls, const wchar_t *text, DWORD style, int id)
{
	return CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 10, 10, g_hwnd, (HMENU)(INT_PTR)id,
			       GetModuleHandleW(NULL), NULL);
}

static void create_controls(void)
{
	add(L"STATIC", APP_NAME, SS_LEFT, ID_TITLE);
	add(L"STATIC", L"Mirror your screen to DJI Goggles 2 or Goggles Integra over USB.", SS_LEFT, ID_SUBTITLE);
	add(L"STATIC", L"Display", SS_RIGHT, ID_LBL_DISPLAY);
	add(L"STATIC", L"Bitrate", SS_RIGHT, ID_LBL_BITRATE);
	add(L"STATIC", L"Frame rate", SS_RIGHT, ID_LBL_FPS);
	add(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, ID_DISPLAY);
	add(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, ID_BITRATE);
	add(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, ID_FPS);
	add(L"STATIC", L"", SS_OWNERDRAW, ID_DOT);
	add(L"STATIC", L"", SS_LEFT | SS_ENDELLIPSIS, ID_STATUS);
	add(L"STATIC", L"", SS_LEFT | SS_ENDELLIPSIS, ID_DETAIL);
	add(L"STATIC", L"", SS_LEFT, ID_STATS);
	add(L"BUTTON", L"Start Streaming", BS_DEFPUSHBUTTON | WS_TABSTOP, ID_START);
	add(L"STATIC",
	    L"Use a USB-A to USB-C data cable (USB-C to USB-C won't work). On the goggles, open More \u2192 DJI "
	    L"Virtual Flight. Needs DJI Assistant 2 installed once for the USB driver.",
	    SS_LEFT, ID_HELP);

	DWORD saved_bitrate = reg_get_dword(L"BitrateMbps", 16), saved_fps = reg_get_dword(L"Fps", 60);
	for (size_t i = 0; i < sizeof(BITRATES) / sizeof(*BITRATES); i++) {
		wchar_t t[40];
		_snwprintf(t, 39, L"%d Mbit/s%ls", BITRATES[i], BITRATES[i] == 16 ? L" (default)" : L"");
		t[39] = 0;
		SendMessageW(item(ID_BITRATE), CB_ADDSTRING, 0, (LPARAM)t);
		if ((DWORD)BITRATES[i] == saved_bitrate)
			SendMessageW(item(ID_BITRATE), CB_SETCURSEL, i, 0);
	}
	for (size_t i = 0; i < sizeof(FPS_LIST) / sizeof(*FPS_LIST); i++) {
		wchar_t t[40];
		_snwprintf(t, 39, L"%d fps%ls", FPS_LIST[i], FPS_LIST[i] == 60 ? L" (default)" : L"");
		t[39] = 0;
		SendMessageW(item(ID_FPS), CB_ADDSTRING, 0, (LPARAM)t);
		if ((DWORD)FPS_LIST[i] == saved_fps)
			SendMessageW(item(ID_FPS), CB_SETCURSEL, i, 0);
	}
	if (SendMessageW(item(ID_BITRATE), CB_GETCURSEL, 0, 0) < 0)
		SendMessageW(item(ID_BITRATE), CB_SETCURSEL, 2, 0);
	if (SendMessageW(item(ID_FPS), CB_GETCURSEL, 0, 0) < 0)
		SendMessageW(item(ID_FPS), CB_SETCURSEL, 0, 0);
	fill_displays();
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	switch (msg) {
	case WM_CREATE:
		g_hwnd = hwnd;
		g_dji_driver = dji_driver_installed();
		g_dpi = GetDpiForWindow(hwnd);
		make_fonts();
		create_controls();
		layout();
		update_status();
		return 0;
	case WM_COMMAND:
		if (LOWORD(wp) == ID_START && HIWORD(wp) == BN_CLICKED) {
			if (g_engine)
				stop_streaming();
			else
				start_streaming();
			update_status();
		}
		return 0;
	case WM_TIMER:
		if (wp == TIMER_STATUS)
			update_status();
		return 0;
	case WM_DISPLAYCHANGE:
		if (!g_engine)
			fill_displays();
		return 0;
	case WM_DPICHANGED: {
		g_dpi = HIWORD(wp);
		make_fonts();
		RECT *r = (RECT *)lp;
		SetWindowPos(hwnd, NULL, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER);
		layout();
		return 0;
	}
	case WM_CTLCOLORSTATIC: {
		HDC dc = (HDC)wp;
		int id = GetDlgCtrlID((HWND)lp);
		SetBkMode(dc, TRANSPARENT);
		SetTextColor(dc, (id == ID_SUBTITLE || id == ID_DETAIL || id == ID_HELP || id == ID_STATS)
					 ? GetSysColor(COLOR_GRAYTEXT)
					 : GetSysColor(COLOR_WINDOWTEXT));
		return (LRESULT)g_bg;
	}
	case WM_DRAWITEM: {
		DRAWITEMSTRUCT *di = (DRAWITEMSTRUCT *)lp;
		if (di->CtlID == ID_DOT) {
			FillRect(di->hDC, &di->rcItem, g_bg);
			HBRUSH b = CreateSolidBrush(g_dot_color);
			HGDIOBJ ob = SelectObject(di->hDC, b);
			HGDIOBJ op = SelectObject(di->hDC, GetStockObject(NULL_PEN));
			Ellipse(di->hDC, di->rcItem.left, di->rcItem.top, di->rcItem.right + 1, di->rcItem.bottom + 1);
			SelectObject(di->hDC, ob);
			SelectObject(di->hDC, op);
			DeleteObject(b);
			return TRUE;
		}
		break;
	}
	case WM_CLOSE:
		stop_streaming();
		DestroyWindow(hwnd);
		return 0;
	case WM_DESTROY:
		PostQuitMessage(0);
		return 0;
	}
	return DefWindowProcW(hwnd, msg, wp, lp);
}

/* Render the window into a 32-bit BMP (used for screenshots in CI). */
static bool snapshot(HWND hwnd, const wchar_t *path)
{
	RECT rc;
	GetWindowRect(hwnd, &rc);
	int w = rc.right - rc.left, h = rc.bottom - rc.top;
	HDC screen = GetDC(NULL);
	HDC mem = CreateCompatibleDC(screen);
	BITMAPINFO bi = {0};
	bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
	bi.bmiHeader.biWidth = w;
	bi.bmiHeader.biHeight = h; /* bottom-up, as BMP files store it */
	bi.bmiHeader.biPlanes = 1;
	bi.bmiHeader.biBitCount = 32;
	bi.bmiHeader.biCompression = BI_RGB;
	void *bits = NULL;
	HBITMAP bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
	ReleaseDC(NULL, screen);
	if (!bmp) {
		DeleteDC(mem);
		return false;
	}
	HGDIOBJ old = SelectObject(mem, bmp);
	bool ok = PrintWindow(hwnd, mem, PW_RENDERFULLCONTENT) != 0;
	GdiFlush();
	if (ok) {
		FILE *f = _wfopen(path, L"wb");
		ok = f != NULL;
		if (f) {
			DWORD img = (DWORD)w * h * 4;
			BITMAPFILEHEADER fh = {0};
			fh.bfType = 0x4D42;
			fh.bfOffBits = sizeof(fh) + sizeof(bi.bmiHeader);
			fh.bfSize = fh.bfOffBits + img;
			ok = fwrite(&fh, sizeof(fh), 1, f) == 1 && fwrite(&bi.bmiHeader, sizeof(bi.bmiHeader), 1, f) == 1 &&
			     fwrite(bits, 1, img, f) == img;
			fclose(f);
		}
	}
	SelectObject(mem, old);
	DeleteObject(bmp);
	DeleteDC(mem);
	return ok;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmd, int show)
{
	(void)prev;
	(void)cmd;
	int argc = 0;
	wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
	const wchar_t *snapshot_path = NULL;
	for (int i = 1; argv && i < argc; i++) {
		if (!wcscmp(argv[i], L"--snapshot") && i + 1 < argc)
			snapshot_path = argv[++i];
		else if (!wcscmp(argv[i], L"--demo-streaming"))
			g_demo = true;
	}
	INITCOMMONCONTROLSEX icc = {.dwSize = sizeof(icc), .dwICC = ICC_STANDARD_CLASSES};
	InitCommonControlsEx(&icc);
	g_bg = GetSysColorBrush(COLOR_WINDOW);

	WNDCLASSEXW wc = {.cbSize = sizeof(wc)};
	wc.lpfnWndProc = wnd_proc;
	wc.hInstance = inst;
	wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
	wc.hbrBackground = g_bg;
	wc.lpszClassName = L"GogglesStreamWindow";
	wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
	wc.hIconSm = wc.hIcon;
	RegisterClassExW(&wc);

	HWND hwnd = CreateWindowExW(0, wc.lpszClassName, APP_NAME, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
				    CW_USEDEFAULT, CW_USEDEFAULT, 500, 420, NULL, NULL, inst, NULL);
	if (!hwnd)
		return 1;
	ShowWindow(hwnd, show);
	UpdateWindow(hwnd);
	if (snapshot_path) {
		update_status();
		UpdateWindow(hwnd);
		bool ok = snapshot(hwnd, snapshot_path);
		DestroyWindow(hwnd);
		return ok ? 0 : 1;
	}

	MSG msg;
	while (GetMessageW(&msg, NULL, 0, 0) > 0) {
		if (!IsDialogMessageW(hwnd, &msg)) {
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
	}
	return 0;
}
