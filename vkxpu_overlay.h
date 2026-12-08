/*
 * VK-XPU overlay - always-on-top, text-only floating panel (no box), glued to a screen corner.
 *
 * Included by main.cpp INSIDE its anonymous namespace, after vkxpu_sensors.h.
 *
 * How it works
 *   - A borderless, layered, TOPMOST, non-activating tool window (it never steals focus
 *     from the game / application underneath it).
 *   - A 250 ms timer finds the foreground application (exe name) and asks
 *     vk::shouldShow(settings, exe):  global switch AND per-application rule.
 *   - Unlocked: drag anywhere to move, drag the right/bottom edge or corner to resize
 *     (resizing scales the whole panel), mouse wheel = scale, right-click = menu,
 *     double-click = open VK-XPU.
 *   - Locked: the window becomes click-through (WS_EX_TRANSPARENT) so it never blocks the app.
 *
 * Limitation (Windows): exclusive-fullscreen DirectX games bypass the desktop compositor and
 * hide every normal window. Borderless / windowed / "fullscreen optimised" games work.
 */
#ifndef VKXPU_OVERLAY_H
#define VKXPU_OVERLAY_H

const UINT WM_VK_OVERLAY_CHANGED = WM_APP + 10; /* overlay -> main: position/scale changed, please save */
const UINT WM_VK_OVERLAY_OPEN = WM_APP + 11;    /* overlay -> main: show the settings window            */
const UINT WM_VK_OVERLAY_MENU = WM_APP + 12;    /* overlay -> main: show control menu at (wParam,lParam) */

inline COLORREF toColorRef(vk::Rgb c) { return RGB((c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF); }

/* ---------------------------------------------------------------- */
/* Process / window helpers                                          */
/* ---------------------------------------------------------------- */

std::string ownExeName() {
	char buf[MAX_PATH * 2];
	DWORD n = GetModuleFileNameA(NULL, buf, sizeof(buf));
	return vk::baseName(std::string(buf, n));
}

bool windowCloaked(HWND h) {
	static bool tried = false;
	typedef HRESULT(WINAPI * Fn)(HWND, DWORD, PVOID, DWORD);
	static Fn f = NULL;
	if (!tried) {
		tried = true;
		HMODULE m = LoadLibraryA("dwmapi.dll");
		if (m) f = reinterpret_cast<Fn>(reinterpret_cast<void *>(GetProcAddress(m, "DwmGetWindowAttribute")));
	}
	if (!f) return false;
	int cloaked = 0;
	return f(h, 14 /* DWMWA_CLOAKED */, &cloaked, sizeof(cloaked)) == S_OK && cloaked != 0;
}

struct RunningApp {
	std::string exe, title;
	DWORD pid;
	RunningApp() : pid(0) {}
};

BOOL CALLBACK enumAppWindows(HWND h, LPARAM l) {
	std::vector<RunningApp> *out = reinterpret_cast<std::vector<RunningApp> *>(l);
	if (!IsWindowVisible(h) || GetWindow(h, GW_OWNER)) return TRUE;
	LONG ex = GetWindowLongA(h, GWL_EXSTYLE);
	if ((ex & WS_EX_TOOLWINDOW) && !(ex & WS_EX_APPWINDOW)) return TRUE;
	char cls[64] = {};
	GetClassNameA(h, cls, sizeof(cls) - 1);
	if (!strcmp(cls, "Progman") || !strcmp(cls, "WorkerW") || !strcmp(cls, "Shell_TrayWnd") ||
		!strcmp(cls, "Shell_SecondaryTrayWnd") || !strcmp(cls, "VKXPUOverlay"))
		return TRUE;
	if (windowCloaked(h)) return TRUE;
	char title[256] = {};
	if (GetWindowTextA(h, title, sizeof(title) - 1) <= 0) return TRUE;
	DWORD pid = 0;
	GetWindowThreadProcessId(h, &pid);
	std::string exe = exeOfPid(pid);
	if (exe.empty()) return TRUE;
	for (size_t i = 0; i < out->size(); i++)
		if (vk::iequals((*out)[i].exe, exe)) return TRUE;
	RunningApp a;
	a.exe = exe;
	a.title = title;
	a.pid = pid;
	out->push_back(a);
	return TRUE;
}

std::vector<RunningApp> listRunningApps() {
	std::vector<RunningApp> v;
	EnumWindows(&enumAppWindows, reinterpret_cast<LPARAM>(&v));
	bool haveShell = false;
	for (size_t i = 0; i < v.size(); i++)
		if (vk::iequals(v[i].exe, "explorer.exe")) { haveShell = true; v[i].title = "Desktop, taskbar and File Explorer"; }
	if (!haveShell) {
		RunningApp a;
		a.exe = "explorer.exe";
		a.title = "Desktop, taskbar and File Explorer";
		v.push_back(a);
	}
	std::sort(v.begin(), v.end(), [](const RunningApp &a, const RunningApp &b) {
		return vk::lower(a.exe) < vk::lower(b.exe);
	});
	return v;
}

/* ---------------------------------------------------------------- */
/* The overlay                                                       */
/* ---------------------------------------------------------------- */

/* 32-bit top-down DIB section used as an alpha canvas */
struct Dib {
	HDC dc;
	HBITMAP bmp;
	HGDIOBJ old;
	DWORD *px;
	int w, h;
	Dib() : dc(NULL), bmp(NULL), old(NULL), px(NULL), w(0), h(0) {}
	~Dib() { release(); }
	bool make(int W, int H) {
		release();
		if (W <= 0 || H <= 0) return false;
		BITMAPINFO bi;
		memset(&bi, 0, sizeof(bi));
		bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
		bi.bmiHeader.biWidth = W;
		bi.bmiHeader.biHeight = -H;
		bi.bmiHeader.biPlanes = 1;
		bi.bmiHeader.biBitCount = 32;
		bi.bmiHeader.biCompression = BI_RGB;
		void *bits = NULL;
		dc = CreateCompatibleDC(NULL);
		if (!dc) return false;
		bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
		if (!bmp || !bits) { release(); return false; }
		old = SelectObject(dc, bmp);
		px = static_cast<DWORD *>(bits);
		w = W; h = H;
		memset(px, 0, static_cast<size_t>(W) * H * 4);
		return true;
	}
	void clear() { if (px) memset(px, 0, static_cast<size_t>(w) * h * 4); }
	void release() {
		if (dc && old) SelectObject(dc, old);
		if (bmp) DeleteObject(bmp);
		if (dc) DeleteDC(dc);
		dc = NULL; bmp = NULL; old = NULL; px = NULL; w = h = 0;
	}
};

class Overlay {
public:
	enum LineKind { L_HEADER, L_ROW, L_GRAPH };
	struct Line {
		LineKind kind;
		std::string label, v1, u1, v2, u2;
		vk::Rgb color, c1, c2;
		Line() : kind(L_ROW), color(0), c1(0), c2(0) {}
	};

	Overlay()
		: hwnd_(NULL), notify_(NULL), cfg_(NULL), icon_(NULL), dpi_(96), W_(340), H_(100), shown_(false),
		  lastSample_(0), lastTop_(0), targetPid_(0), targetHwnd_(NULL), fName_(NULL), fValue_(NULL), fSmall_(NULL),
		  fontScale_(-1), fontFace_(-1), sizing_(false), posX_(0), posY_(0) {}

	bool create(HINSTANCE inst, HWND notify, vk::OverlaySettings *cfg, HICON icon) {
		notify_ = notify;
		cfg_ = cfg;
		icon_ = icon;
		self_ = ownExeName();
		HDC sdc = GetDC(NULL);
		dpi_ = GetDeviceCaps(sdc, LOGPIXELSY);
		ReleaseDC(NULL, sdc);
		if (dpi_ <= 0) dpi_ = 96;

		WNDCLASSEXA wc;
		memset(&wc, 0, sizeof(wc));
		wc.cbSize = sizeof(wc);
		wc.lpfnWndProc = &Overlay::proc;
		wc.hInstance = inst;
		wc.hCursor = LoadCursorA(NULL, IDC_SIZEALL);
		wc.lpszClassName = "VKXPUOverlay";
		if (!RegisterClassExA(&wc)) return false;
		hwnd_ = CreateWindowExA(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
			"VKXPUOverlay", "VK-XPU Overlay", WS_POPUP, 0, 0, W_, H_, NULL, NULL, inst, this);
		if (!hwnd_) return false;
		applySettings();
		SetTimer(hwnd_, 1, 250, NULL);
		return true;
	}

	void destroy() {
		if (hwnd_) {
			KillTimer(hwnd_, 1);
			DestroyWindow(hwnd_);
			hwnd_ = NULL;
		}
		freeFonts();
	}

	HWND hwnd() const { return hwnd_; }
	bool shown() const { return shown_; }
	const std::string &targetExe() const { return targetExe_; }
	/* last "real" application that was in front (ignores the desktop shell and VK-XPU itself) */
	const std::string &lastApp() const { return lastApp_; }
	Sensors &sensors() { return sensors_; }

	/* call after ANY change of *cfg_ made outside the overlay */
	void applySettings() {
		if (!hwnd_) return;
		/* pinned or locked: mouse clicks pass straight through to the application underneath */
		bool through = cfg_->locked || cfg_->pin >= 0;
		LONG_PTR ex = GetWindowLongPtrA(hwnd_, GWL_EXSTYLE);
		LONG_PTR want = through ? (ex | WS_EX_TRANSPARENT) : (ex & ~static_cast<LONG_PTR>(WS_EX_TRANSPARENT));
		if (want != ex) SetWindowLongPtrA(hwnd_, GWL_EXSTYLE, want);
		ensureFonts();
		computeLayout();
		onTimer();
		render();
	}

	/* glue to a screen corner: 0 top-left, 1 top-right, 2 bottom-left, 3 bottom-right, -1 free */
	void snap(int corner) {
		cfg_->pin = vk::clampi(corner, -1, 3);
		applySettings();
		PostMessageA(notify_, WM_VK_OVERLAY_CHANGED, 0, 0);
	}

private:
	/* ---- geometry ---- */
	int U(int v) const { return MulDiv(v, cfg_->scale * dpi_, 100 * 96); }
	int baseWidth100() const { return MulDiv(340, dpi_, 96); }

	/* ---- fonts ---- */
	HFONT mk(int px, int weight) const {
		return CreateFontA(-std::max(8, U(px)), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
			OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
			vk::kFontNames[cfg_->font]);
	}
	void freeFonts() {
		HFONT *f[] = {&fName_, &fValue_, &fSmall_};
		for (int i = 0; i < 3; i++) if (*f[i]) { DeleteObject(*f[i]); *f[i] = NULL; }
		fontScale_ = fontFace_ = -1;
	}
	void ensureFonts() {
		if (fontScale_ == cfg_->scale && fontFace_ == cfg_->font && fName_) return;
		freeFonts();
		fName_ = mk(21, FW_BOLD);
		fValue_ = mk(21, FW_BOLD);
		fSmall_ = mk(13, FW_BOLD);
		fontScale_ = cfg_->scale;
		fontFace_ = cfg_->font;
	}

	/* ---- content ---- */
	vk::Rgb accentColor() const {
		return cfg_->accent >= 0 ? vk::kAccents[cfg_->accent] : vk::kThemes[cfg_->theme].accent;
	}

	vk::Rgb statusColor(double v, double warn, double crit, vk::Rgb normal) const {
		if (!cfg_->statusColors) return normal;
		if (v >= crit) return 0xF87171;
		if (v >= warn) return 0xFBBF24;
		return 0x4ADE80;
	}

	static std::string num(const char *f, double v) { return fmt(f, v); }
	static std::string clockText(double mhz) { return mhz >= 1000.0 ? num("%.2f", mhz / 1000.0) : num("%.0f", mhz); }
	static const char *clockUnit(double mhz) { return mhz >= 1000.0 ? "GHz" : "MHz"; }

	Line &addRow(const std::string &label, vk::Rgb labelColor) {
		Line l;
		l.kind = L_ROW; l.label = label; l.color = labelColor;
		lines_.push_back(l);
		return lines_.back();
	}

	void buildLines() {
		lines_.clear();
		const vk::Theme &th = vk::kThemes[cfg_->theme];
		const Snapshot &s = sensors_.snap();
		const vk::OverlaySettings &c = *cfg_;
		const vk::Rgb val = th.text;

		if (c.metricOn(vk::M_HEADER)) {
			Line &l = addRow("VK-XPU", accentColor());
			l.kind = L_HEADER;
			if (c.metricOn(vk::M_CLOCK)) {
				SYSTEMTIME st;
				GetLocalTime(&st);
				l.v1 = fmt("%02d:%02d", st.wHour, st.wMinute);
				l.c1 = th.dim;
			}
		} else if (c.metricOn(vk::M_CLOCK)) {
			SYSTEMTIME st;
			GetLocalTime(&st);
			Line &l = addRow("Time", th.gpu);
			l.v1 = fmt("%02d:%02d", st.wHour, st.wMinute); l.c1 = val;
		}

		/* ---- GPU: name | temperature | load  (one line, like the reference) ---- */
		bool gName = c.metricOn(vk::M_GPU_NAME);
		bool gTemp = c.metricOn(vk::M_GPU_TEMP) && s.gpuTemp >= 0;
		bool gLoad = c.metricOn(vk::M_GPU_LOAD) && s.gpuLoad >= 0;
		if (gName || gTemp || gLoad) {
			Line &l = addRow(gName ? (s.gpuName.empty() ? "GPU" : s.gpuName) : "GPU", th.gpu);
			if (gTemp) { l.v1 = num("%.0f", s.gpuTemp); l.u1 = "\xB0" "C"; l.c1 = statusColor(s.gpuTemp, 65, 80, val); }
			if (gLoad) { l.v2 = num("%.0f", s.gpuLoad); l.u2 = "%"; l.c2 = statusColor(s.gpuLoad, 50, 80, val); }
		}
		if (c.metricOn(vk::M_GPU_CLOCK) && s.gpuClockMHz >= 0) {
			Line &l = addRow("GPU Clock", th.gpu);
			l.v1 = clockText(s.gpuClockMHz); l.u1 = clockUnit(s.gpuClockMHz); l.c1 = val;
		}
		if (c.metricOn(vk::M_GPU_FAN) && s.gpuFan >= 0) {
			Line &l = addRow("GPU Fan Speed", th.gpu);
			l.v1 = num("%.0f", s.gpuFan); l.u1 = "%"; l.c1 = val;
		}
		if (c.metricOn(vk::M_GPU_POWER) && s.gpuPower >= 0) {
			Line &l = addRow("GPU Power", th.gpu);
			l.v1 = num("%.0f", s.gpuPower); l.u1 = "W"; l.c1 = val;
		}
		if (c.metricOn(vk::M_GPU_VRAM) && s.vramUsedGB >= 0) {
			Line &l = addRow("VRAM", th.gpu);
			l.v1 = s.vramTotalGB > 0 ? fmt("%.1f / %.1f", s.vramUsedGB, s.vramTotalGB) : num("%.1f", s.vramUsedGB);
			l.u1 = "GB"; l.c1 = val;
		}

		/* ---- CPU: name | temperature | load ---- */
		bool cName = c.metricOn(vk::M_CPU_NAME);
		bool cTemp = c.metricOn(vk::M_CPU_TEMP) && s.cpuTemp > 0;
		bool cLoad = c.metricOn(vk::M_CPU_LOAD);
		if (cName || cTemp || cLoad) {
			Line &l = addRow(cName ? (s.cpuName.empty() ? "CPU" : s.cpuName) : "CPU", th.cpu);
			if (cTemp) { l.v1 = num("%.0f", s.cpuTemp); l.u1 = "\xB0" "C"; l.c1 = statusColor(s.cpuTemp, 65, 85, val); }
			if (cLoad) { l.v2 = num("%.0f", s.cpuLoad); l.u2 = "%"; l.c2 = statusColor(s.cpuLoad, 50, 80, val); }
		}
		if (c.metricOn(vk::M_CPU_CLOCK) && s.cpuClockMHz > 0) {
			Line &l = addRow("CPU Clock", th.cpu);
			l.v1 = clockText(s.cpuClockMHz); l.u1 = clockUnit(s.cpuClockMHz); l.c1 = val;
		}

		/* ---- RAM (used, in MB like the reference) ---- */
		if (c.metricOn(vk::M_RAM) && s.ramTotalGB > 0) {
			Line &l = addRow("RAM", th.cpu);
			l.v1 = num("%.0f", s.ramUsedGB * 1024.0); l.u1 = "MB"; l.c1 = statusColor(s.ramPct, 70, 90, val);
		}

		/* ---- FPS (always shown when enabled, in every application) ---- */
		if (c.metricOn(vk::M_FPS)) {
			std::string api = s.fpsApi.empty() ? std::string("FPS") : s.fpsApi;
			Line &l = addRow(api, th.ram);
			l.v1 = s.fps >= 0 ? num("%.0f", s.fps) : "--";
			l.u1 = "FPS";
			l.c1 = th.fps;
		}
		if (c.metricOn(vk::M_FRAMETIME) && s.frameMs >= 0) {
			Line &l = addRow("Frame time", th.ram);
			l.v1 = num("%.1f", s.frameMs); l.u1 = "ms"; l.c1 = th.fps;
		}
		if (c.metricOn(vk::M_FPS_GRAPH) && sensors_.fps().state() == FpsMonitor::Active) {
			Line l;
			l.kind = L_GRAPH; l.color = accentColor();
			lines_.push_back(l);
		}
		if (lines_.empty()) { Line &l = addRow("No metrics selected", th.dim); (void)l; }
	}

	int lineHeight(const Line &l) const {
		switch (l.kind) {
			case L_HEADER: return U(28);
			case L_ROW:    return U(30);
			case L_GRAPH:  return U(40);
		}
		return 0;
	}

	void computeLayout() {
		if (!cfg_) return;
		ensureFonts();
		buildLines();
		int h = U(6);
		for (size_t i = 0; i < lines_.size(); i++) h += lineHeight(lines_[i]);
		H_ = h + U(6);
		W_ = U(340);
	}

	/* ---- position ---- */
	void computePos() {
		if (cfg_->pin >= 0) {
			HWND ref = (targetHwnd_ && IsWindowVisible(targetHwnd_)) ? targetHwnd_ : GetDesktopWindow();
			HMONITOR mon = MonitorFromWindow(ref, MONITOR_DEFAULTTOPRIMARY);
			MONITORINFO mi;
			memset(&mi, 0, sizeof(mi));
			mi.cbSize = sizeof(mi);
			if (GetMonitorInfoA(mon, &mi)) {
				/* flush with the screen edge; the text itself is inset by the row padding */
				posX_ = (cfg_->pin & 1) ? mi.rcMonitor.right - W_ : mi.rcMonitor.left;
				posY_ = (cfg_->pin & 2) ? mi.rcMonitor.bottom - H_ : mi.rcMonitor.top;
				return;
			}
		}
		clampToScreen();
		posX_ = cfg_->posX;
		posY_ = cfg_->posY;
	}

	void clampToScreen() {
		int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
		int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
		bool visible = cfg_->posX + W_ > vx + 20 && cfg_->posX < vx + vw - 20 &&
			cfg_->posY + H_ > vy + 20 && cfg_->posY < vy + vh - 20;
		if (!visible) { cfg_->posX = vx + vw - W_; cfg_->posY = vy; }
	}

	/* ---- visibility / target tracking ---- */
	void updateTarget() {
		HWND fg = GetForegroundWindow();
		if (!fg || fg == hwnd_) return; /* keep the previous target while we ourselves are in front (menus) */
		char cls[64] = {};
		GetClassNameA(fg, cls, sizeof(cls) - 1);
		if (!strcmp(cls, "#32768")) return; /* a popup menu is open */
		DWORD pid = 0;
		GetWindowThreadProcessId(fg, &pid);
		if (!pid) return;
		targetHwnd_ = fg;
		if (pid != targetPid_ || targetExe_.empty()) {
			targetPid_ = pid;
			targetExe_ = exeOfPid(pid);
		}
		if (!targetExe_.empty() && !vk::iequals(targetExe_, "explorer.exe") && !vk::iequals(targetExe_, self_))
			lastApp_ = targetExe_;
	}

	void setShown(bool on) {
		if (on == shown_) return;
		shown_ = on;
		if (on) {
			sensors_.setFpsTarget(targetPid_, targetExe_);
			sensors_.update();
			lastSample_ = GetTickCount();
			computeLayout();
			SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, W_, H_, SWP_NOMOVE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
			render();
		} else {
			ShowWindow(hwnd_, SW_HIDE);
		}
	}

	void onTimer() {
		if (!hwnd_) return;
		updateTarget();
		bool want = vk::shouldShow(*cfg_, targetExe_);
		if (want != shown_) setShown(want);
		if (!shown_) return;
		DWORD now = GetTickCount();
		if (now - lastSample_ >= static_cast<DWORD>(cfg_->interval)) {
			lastSample_ = now;
			sensors_.setFpsTarget(targetPid_, targetExe_);
			sensors_.update();
			computeLayout();
			render();
		}
		if (now - lastTop_ >= 1000) { /* other topmost windows can push us down: re-assert */
			lastTop_ = now;
			SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
		}
	}

	/* ---- drawing on the alpha canvas ---- */
	int textWidth(HFONT f, const std::string &s) {
		HGDIOBJ of = SelectObject(mask_.dc, f);
		SIZE sz = {0, 0};
		GetTextExtentPoint32A(mask_.dc, s.c_str(), static_cast<int>(s.size()), &sz);
		SelectObject(mask_.dc, of);
		return sz.cx;
	}

	/* composite the coverage found in mask_ (rect) onto canvas_, shifted by dx,dy, tinted with `color` */
	void blendMask(int x0, int y0, int w, int h, int dx, int dy, vk::Rgb color, int amul) {
		const int cr = (color >> 16) & 255, cg = (color >> 8) & 255, cb = color & 255;
		for (int y = 0; y < h; y++) {
			int sy = y0 + y, ty = sy + dy;
			if (sy < 0 || sy >= mask_.h || ty < 0 || ty >= canvas_.h) continue;
			for (int x = 0; x < w; x++) {
				int sx = x0 + x, tx = sx + dx;
				if (sx < 0 || sx >= mask_.w || tx < 0 || tx >= canvas_.w) continue;
				int cov = static_cast<int>(mask_.px[sy * mask_.w + sx] & 0xFF) * amul / 255;
				if (!cov) continue;
				DWORD d = canvas_.px[ty * canvas_.w + tx];
				int inv = 255 - cov;
				int na = cov + static_cast<int>(d >> 24) * inv / 255;
				int nr = cr * cov / 255 + static_cast<int>((d >> 16) & 255) * inv / 255;
				int ng = cg * cov / 255 + static_cast<int>((d >> 8) & 255) * inv / 255;
				int nb = cb * cov / 255 + static_cast<int>(d & 255) * inv / 255;
				canvas_.px[ty * canvas_.w + tx] = (static_cast<DWORD>(na) << 24) | (static_cast<DWORD>(nr) << 16) |
					(static_cast<DWORD>(ng) << 8) | static_cast<DWORD>(nb);
			}
		}
	}

	void drawText(const std::string &s, HFONT f, vk::Rgb c, int x, int y, int w, int h, UINT fl) {
		if (s.empty() || w <= 0 || h <= 0) return;
		int x0 = std::max(0, x), y0 = std::max(0, y);
		int x1 = std::min(mask_.w, x + w), y1 = std::min(mask_.h, y + h);
		if (x1 <= x0 || y1 <= y0) return;
		for (int yy = y0; yy < y1; yy++) memset(&mask_.px[yy * mask_.w + x0], 0, static_cast<size_t>(x1 - x0) * 4);
		RECT r = {x, y, x + w, y + h};
		HGDIOBJ of = SelectObject(mask_.dc, f);
		SetBkMode(mask_.dc, TRANSPARENT);
		SetTextColor(mask_.dc, RGB(255, 255, 255));
		DrawTextA(mask_.dc, s.c_str(), static_cast<int>(s.size()), &r, fl | DT_NOPREFIX | DT_SINGLELINE | DT_VCENTER);
		SelectObject(mask_.dc, of);
		int sh = std::max(1, U(1));
		blendMask(x0, y0, x1 - x0, y1 - y0, sh, sh, 0x000000, 190); /* soft shadow keeps text readable on any scene */
		blendMask(x0, y0, x1 - x0, y1 - y0, 0, 0, c, 255);
	}

	void fillRectAlpha(int x, int y, int w, int h, int alphaPct) {
		DWORD a = static_cast<DWORD>(std::max(0, std::min(255, alphaPct * 255 / 100)));
		for (int yy = std::max(0, y); yy < std::min(canvas_.h, y + h); yy++)
			for (int xx = std::max(0, x); xx < std::min(canvas_.w, x + w); xx++)
				canvas_.px[yy * canvas_.w + xx] = a << 24; /* black, premultiplied */
	}

	void drawGraph(int x, int y, int w, int h, vk::Rgb color) {
		const std::vector<double> &hs = sensors_.fpsHistory();
		if (hs.size() < 2 || w < 4 || h < 4) return;
		double mx = 60.0;
		for (size_t i = 0; i < hs.size(); i++) mx = std::max(mx, hs[i]);
		mx *= 1.1;
		const int thick = std::max(1, U(2));
		int prevX = 0, prevY = 0;
		for (size_t i = 0; i < hs.size(); i++) {
			int px = x + static_cast<int>(static_cast<double>(w - 1) * static_cast<double>(i) / (hs.size() - 1));
			int py = y + h - 1 - static_cast<int>((h - 1) * hs[i] / mx);
			if (i > 0) {
				int steps = std::max(1, std::abs(px - prevX));
				for (int k = 0; k <= steps; k++) {
					int qx = prevX + (px - prevX) * k / steps, qy = prevY + (py - prevY) * k / steps;
					for (int ty = 0; ty < thick; ty++)
						for (int tx = 0; tx < thick; tx++) setPixel(qx + tx, qy + ty, color);
				}
			}
			prevX = px; prevY = py;
		}
	}

	void setPixel(int x, int y, vk::Rgb c) {
		if (x < 0 || y < 0 || x >= canvas_.w || y >= canvas_.h) return;
		canvas_.px[y * canvas_.w + x] = (255u << 24) | (c & 0xFFFFFFu);
	}

	void render() {
		if (!hwnd_ || !shown_ || !cfg_) return;
		ensureFonts();
		if (!canvas_.dc || canvas_.w != W_ || canvas_.h != H_) {
			if (!canvas_.make(W_, H_) || !mask_.make(W_, H_)) return;
		}
		canvas_.clear();

		const vk::Theme &th = vk::kThemes[cfg_->theme];
		bool free = cfg_->pin < 0 && !cfg_->locked;
		int bg = cfg_->bgAlpha;
		if (free && bg < 15) bg = 15; /* a nearly invisible backdrop so a free overlay can be grabbed and dragged */
		if (bg > 0) fillRectAlpha(0, 0, W_, H_, bg);

		const int pad = U(10);
		int y = U(6);
		for (size_t i = 0; i < lines_.size(); i++) {
			const Line &l = lines_[i];
			int h = lineHeight(l);
			if (l.kind == L_GRAPH) {
				drawGraph(pad, y + U(4), W_ - 2 * pad, h - U(8), l.color);
				y += h;
				continue;
			}
			int right = W_ - pad;
			const std::string *vals[2] = {&l.v2, &l.v1};
			const std::string *units[2] = {&l.u2, &l.u1};
			vk::Rgb cols[2] = {l.c2, l.c1};
			for (int k = 0; k < 2; k++) {
				if (vals[k]->empty()) continue;
				int uw = units[k]->empty() ? 0 : textWidth(fSmall_, *units[k]) + U(3);
				int vw = textWidth(fValue_, *vals[k]);
				if (uw) drawText(*units[k], fSmall_, th.dim, right - uw + U(3), y + U(3), uw + U(2), h - U(3), DT_LEFT);
				drawText(*vals[k], fValue_, cols[k], right - uw - vw, y, vw + U(3), h, DT_LEFT);
				right -= uw + vw + U(16);
			}
			drawText(l.label, fName_, l.color, pad, y, std::max(0, right - pad), h, DT_LEFT | DT_END_ELLIPSIS);
			y += h;
		}

		GdiFlush();
		computePos();
		POINT dst = {posX_, posY_};
		SIZE sz = {W_, H_};
		POINT src = {0, 0};
		BLENDFUNCTION bf;
		bf.BlendOp = AC_SRC_OVER;
		bf.BlendFlags = 0;
		bf.SourceConstantAlpha = static_cast<BYTE>(cfg_->opacity * 255 / 100);
		bf.AlphaFormat = AC_SRC_ALPHA;
		UpdateLayeredWindow(hwnd_, NULL, &dst, &sz, canvas_.dc, &src, 0, &bf, ULW_ALPHA);
	}

	/* ---- window procedure ---- */
	static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l) {
		Overlay *self = NULL;
		if (m == WM_NCCREATE) {
			self = static_cast<Overlay *>(reinterpret_cast<CREATESTRUCTA *>(l)->lpCreateParams);
			self->hwnd_ = h;
			SetWindowLongPtrA(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
		} else {
			self = reinterpret_cast<Overlay *>(GetWindowLongPtrA(h, GWLP_USERDATA));
		}
		return self ? self->handle(m, w, l) : DefWindowProcA(h, m, w, l);
	}

	LRESULT handle(UINT m, WPARAM w, LPARAM l) {
		switch (m) {
			case WM_ERASEBKGND:
				return 1;

			case WM_MOUSEACTIVATE:
				return MA_NOACTIVATE;

			case WM_TIMER:
				onTimer();
				return 0;

			case WM_NCHITTEST: {
				if (cfg_->locked || cfg_->pin >= 0) return HTTRANSPARENT;
				POINT p = {static_cast<short>(LOWORD(l)), static_cast<short>(HIWORD(l))};
				ScreenToClient(hwnd_, &p);
				int g = U(16), e = U(6);
				if (p.x >= W_ - g && p.y >= H_ - g) return HTBOTTOMRIGHT;
				if (p.x >= W_ - e) return HTRIGHT;
				if (p.y >= H_ - e) return HTBOTTOM;
				return HTCAPTION;
			}

			case WM_SIZING: {
				RECT *rc = reinterpret_cast<RECT *>(l);
				int newW = (w == WMSZ_BOTTOM) ? (rc->bottom - rc->top) * W_ / std::max(1, H_) : rc->right - rc->left;
				int sc = vk::clampi(newW * 100 / std::max(1, baseWidth100()), 50, 250);
				if (sc != cfg_->scale) {
					cfg_->scale = sc;
					computeLayout();
				}
				rc->right = rc->left + W_;
				rc->bottom = rc->top + H_;
				sizing_ = true;
				return TRUE;
			}

			case WM_EXITSIZEMOVE: {
				RECT r;
				GetWindowRect(hwnd_, &r);
				if (cfg_->pin < 0) { cfg_->posX = r.left; cfg_->posY = r.top; }
				if (sizing_) sizing_ = false;
				applySettings();
				PostMessageA(notify_, WM_VK_OVERLAY_CHANGED, 0, 0);
				return 0;
			}

			case WM_MOUSEWHEEL:
				if (!cfg_->locked && cfg_->pin < 0) {
					int d = static_cast<short>(HIWORD(w)) > 0 ? 5 : -5;
					cfg_->scale = vk::clampi(cfg_->scale + d, 50, 250);
					applySettings();
					PostMessageA(notify_, WM_VK_OVERLAY_CHANGED, 0, 0);
				}
				return 0;

			case WM_NCRBUTTONUP:
				PostMessageA(notify_, WM_VK_OVERLAY_MENU, static_cast<WPARAM>(static_cast<short>(LOWORD(l))),
					static_cast<LPARAM>(static_cast<short>(HIWORD(l))));
				return 0;

			case WM_NCLBUTTONDBLCLK:
				PostMessageA(notify_, WM_VK_OVERLAY_OPEN, 0, 0);
				return 0;

			case WM_DISPLAYCHANGE:
				applySettings();
				return 0;
		}
		return DefWindowProcA(hwnd_, m, w, l);
	}

	HWND hwnd_, notify_;
	vk::OverlaySettings *cfg_;
	HICON icon_;
	int dpi_, W_, H_;
	bool shown_;
	DWORD lastSample_, lastTop_;
	DWORD targetPid_;
	HWND targetHwnd_;
	std::string targetExe_, lastApp_, self_;
	HFONT fName_, fValue_, fSmall_;
	int fontScale_, fontFace_;
	bool sizing_;
	int posX_, posY_;
	std::vector<Line> lines_;
	Dib canvas_, mask_;
	Sensors sensors_;
};

#endif
