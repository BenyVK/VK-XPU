/*
 * VK-XPU core logic - pure C++, no Windows dependencies (unit-testable anywhere).
 *
 *  - overlay themes / accents / metric list
 *  - OverlaySettings (global switch, per-application rules, appearance)
 *  - INI serialisation with validation / clamping
 *  - FpsCalc: frames-per-second / frame-time from present timestamps
 */
#ifndef VKXPU_CORE_H
#define VKXPU_CORE_H

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <vector>

namespace vk {

typedef unsigned int Rgb; /* 0xRRGGBB */

/* ------------------------------------------------------------------ */
/* Themes                                                              */
/* ------------------------------------------------------------------ */

struct Theme {
	const char *name;
	Rgb bg, border, text, dim;
	Rgb gpu, cpu, ram, fps; /* group colours */
	Rgb accent, track;
	bool light;
};

static const Theme kThemes[] = {
	/* name           bg        border    text      dim       gpu       cpu       ram       fps       accent    track     light */
	{"Aurora",       0x12142A, 0x34396B, 0xF1EFFF, 0x9096BF, 0xA78BFA, 0xF0ABFC, 0x7DD3FC, 0xFFFFFF, 0xA78BFA, 0x262A4D, false},
	{"Mint Glass",   0x0C1A18, 0x1F4741, 0xE8FFF9, 0x7FA8A0, 0x2DD4BF, 0xFDE68A, 0xA5B4FC, 0xFFFFFF, 0x2DD4BF, 0x173833, false},
	{"Sunset Rose",  0x1C1219, 0x4A2638, 0xFFEDF3, 0xB38A9A, 0xFB7185, 0xF9A8D4, 0xFCD34D, 0xFFFFFF, 0xFB7185, 0x33202C, false},
	{"Deep Ocean",   0x08161F, 0x1B4257, 0xE6F6FF, 0x7FA6BA, 0x38BDF8, 0x818CF8, 0x5EEAD4, 0xFFFFFF, 0x38BDF8, 0x12303F, false},
	{"Frost (light)",0xF7F8FC, 0xC9CFE3, 0x1B1F3B, 0x6B7194, 0x7C3AED, 0xDB2777, 0x0284C7, 0x1B1F3B, 0x7C3AED, 0xDDE1EF, true},
};
static const int kThemeCount = static_cast<int>(sizeof(kThemes) / sizeof(kThemes[0]));

static const Rgb kAccents[] = {0xA78BFA, 0xE879F9, 0xF472B6, 0xFB7185, 0xFBBF24, 0x2DD4BF, 0x38BDF8, 0x818CF8};
static const int kAccentCount = static_cast<int>(sizeof(kAccents) / sizeof(kAccents[0]));

static const char *const kFontNames[] = {"Segoe UI", "Consolas", "Bahnschrift"};
static const int kFontCount = 3;
static const int kIntervals[] = {250, 500, 1000};
static const int kIntervalCount = 3;

/* ------------------------------------------------------------------ */
/* Metrics shown on the overlay                                        */
/* ------------------------------------------------------------------ */

enum Metric {
	M_HEADER, M_CLOCK,
	M_GPU_NAME, M_GPU_LOAD, M_GPU_TEMP, M_GPU_CLOCK, M_GPU_FAN, M_GPU_VRAM, M_GPU_POWER,
	M_CPU_NAME, M_CPU_LOAD, M_CPU_CLOCK, M_CPU_TEMP,
	M_RAM,
	M_FPS, M_FRAMETIME, M_FPS_GRAPH,
	M_COUNT
};

static const char *const kMetricNames[M_COUNT] = {
	"Title bar", "Clock (time of day)",
	"GPU name", "GPU load", "GPU temperature", "GPU clock", "GPU fan speed", "GPU memory (VRAM)", "GPU power draw",
	"CPU name", "CPU load", "CPU clock", "CPU temperature",
	"RAM usage",
	"FPS", "Frame time", "FPS graph",
};

inline unsigned defaultMetrics() {
	unsigned m = 0;
	m |= 1u << M_GPU_NAME; m |= 1u << M_GPU_LOAD; m |= 1u << M_GPU_TEMP; m |= 1u << M_GPU_CLOCK; m |= 1u << M_GPU_FAN;
	m |= 1u << M_CPU_NAME; m |= 1u << M_CPU_LOAD;
	m |= 1u << M_RAM; m |= 1u << M_FPS;
	return m;
}

/* ------------------------------------------------------------------ */
/* String helpers                                                      */
/* ------------------------------------------------------------------ */

inline std::string lower(const std::string &s) {
	std::string r = s;
	for (size_t i = 0; i < r.size(); i++) {
		char c = r[i];
		if (c >= 'A' && c <= 'Z') r[i] = static_cast<char>(c - 'A' + 'a');
	}
	return r;
}

inline bool iequals(const std::string &a, const std::string &b) { return lower(a) == lower(b); }

/* "C:\Games\foo\Game.exe" -> "Game.exe" */
inline std::string baseName(const std::string &path) {
	size_t p = path.find_last_of("\\/");
	return p == std::string::npos ? path : path.substr(p + 1);
}

inline std::string trimStr(const std::string &s) {
	size_t b = s.find_first_not_of(" \t\r\n");
	if (b == std::string::npos) return "";
	size_t e = s.find_last_not_of(" \t\r\n");
	return s.substr(b, e - b + 1);
}

inline int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

/* ------------------------------------------------------------------ */
/* Settings                                                            */
/* ------------------------------------------------------------------ */

struct AppRule {
	std::string exe;
	bool enabled;
};

struct OverlaySettings {
	bool globalOn;      /* master ON/OFF for every application */
	bool closeToTray;   /* closing the main window keeps overlay + hotkeys running in the tray */
	bool defaultShow;   /* apps without a rule: true = show, false = hide */
	bool locked;        /* click-through, position locked */
	bool bars;          /* draw load bars */
	bool statusColors;  /* colour values by load (green/amber/red) */
	int theme;          /* index into kThemes */
	int accent;         /* -1 = theme accent, otherwise kAccents index */
	int opacity;        /* 30..100 % */
	int scale;          /* 50..250 % */
	int radius;         /* (unused, kept for old settings files) */
	int bgAlpha;        /* 0..90 % dark backdrop behind the text (0 = pure text, no box) */
	int pin;            /* -1 free, 0 TL, 1 TR, 2 BL, 3 BR: glued to that screen corner */
	int font;           /* kFontNames index */
	int interval;       /* sensor refresh in ms (250/500/1000) */
	int posX, posY;     /* top-left corner, virtual-screen pixels */
	unsigned metrics;   /* bit mask of Metric */
	std::vector<AppRule> rules;

	OverlaySettings()
		: globalOn(true), closeToTray(true), defaultShow(true), locked(true), bars(false), statusColors(false),
		  theme(0), accent(-1), opacity(100), scale(100), radius(14), bgAlpha(0), pin(1), font(2), interval(500),
		  posX(24), posY(24), metrics(defaultMetrics()) {}

	bool metricOn(int m) const { return (metrics >> m) & 1u; }
	void setMetric(int m, bool on) {
		if (on) metrics |= (1u << m); else metrics &= ~(1u << m);
	}
};

inline void clampSettings(OverlaySettings &s) {
	s.theme = clampi(s.theme, 0, kThemeCount - 1);
	if (s.accent < -1 || s.accent >= kAccentCount) s.accent = -1;
	s.opacity = clampi(s.opacity, 30, 100);
	s.scale = clampi(s.scale, 50, 250);
	s.radius = clampi(s.radius, 0, 28);
	s.bgAlpha = clampi(s.bgAlpha, 0, 90);
	s.pin = clampi(s.pin, -1, 3);
	s.font = clampi(s.font, 0, kFontCount - 1);
	int best = kIntervals[0];
	for (int i = 0; i < kIntervalCount; i++)
		if (std::abs(kIntervals[i] - s.interval) < std::abs(best - s.interval)) best = kIntervals[i];
	s.interval = best;
	s.posX = clampi(s.posX, -32000, 32000);
	s.posY = clampi(s.posY, -32000, 32000);
	s.metrics &= (1u << M_COUNT) - 1u;
}

inline int ruleIndex(const OverlaySettings &s, const std::string &exe) {
	for (size_t i = 0; i < s.rules.size(); i++)
		if (iequals(s.rules[i].exe, exe)) return static_cast<int>(i);
	return -1;
}

/* Overlay enabled for this application?  (does not look at globalOn) */
inline bool appEnabled(const OverlaySettings &s, const std::string &exe) {
	int i = ruleIndex(s, exe);
	return i >= 0 ? s.rules[i].enabled : s.defaultShow;
}

/* THE visibility decision: global switch AND per-application rule. */
inline bool shouldShow(const OverlaySettings &s, const std::string &exe) {
	if (!s.globalOn) return false;
	return appEnabled(s, exe);
}

inline void setAppRule(OverlaySettings &s, const std::string &exe, bool enabled) {
	if (exe.empty()) return;
	int i = ruleIndex(s, exe);
	if (i >= 0) { s.rules[i].enabled = enabled; return; }
	AppRule r;
	r.exe = exe;
	r.enabled = enabled;
	s.rules.push_back(r);
}

/* ------------------------------------------------------------------ */
/* INI (de)serialisation                                               */
/* ------------------------------------------------------------------ */

inline std::string serialize(const OverlaySettings &s) {
	std::string o = "; VK-XPU settings\n[overlay]\n";
	char b[128];
	#define VK_B(k, v) o += std::string(k) + "=" + ((v) ? "1" : "0") + "\n"
	#define VK_I(k, v) do { snprintf(b, sizeof(b), "%s=%d\n", k, static_cast<int>(v)); o += b; } while (0)
	VK_B("global", s.globalOn);
	VK_B("closeToTray", s.closeToTray);
	VK_B("defaultShow", s.defaultShow);
	VK_B("locked", s.locked);
	VK_B("bars", s.bars);
	VK_B("statusColors", s.statusColors);
	VK_I("ver", 2);
	VK_I("pin", s.pin);
	VK_I("bg", s.bgAlpha);
	VK_I("theme", s.theme);
	VK_I("accent", s.accent);
	VK_I("opacity", s.opacity);
	VK_I("scale", s.scale);
	VK_I("radius", s.radius);
	VK_I("font", s.font);
	VK_I("interval", s.interval);
	VK_I("x", s.posX);
	VK_I("y", s.posY);
	snprintf(b, sizeof(b), "metrics=%u\n", s.metrics);
	o += b;
	#undef VK_B
	#undef VK_I
	for (size_t i = 0; i < s.rules.size(); i++)
		o += "app=" + s.rules[i].exe + "|" + (s.rules[i].enabled ? "1" : "0") + "\n";
	return o;
}

/* Parses text produced by serialize(); unknown / malformed lines are ignored.
 * Always leaves `s` valid (clamped). Returns number of recognised keys. */
inline int parse(const std::string &text, OverlaySettings &s) {
	int known = 0, ver = 1;
	size_t pos = 0;
	s.rules.clear();
	while (pos <= text.size()) {
		size_t nl = text.find('\n', pos);
		std::string line = trimStr(text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
		pos = (nl == std::string::npos) ? text.size() + 1 : nl + 1;
		if (line.empty() || line[0] == ';' || line[0] == '#' || line[0] == '[') continue;
		size_t eq = line.find('=');
		if (eq == std::string::npos) continue;
		std::string k = trimStr(line.substr(0, eq)), v = trimStr(line.substr(eq + 1));
		char *end = NULL;
		long n = strtol(v.c_str(), &end, 10);
		bool isNum = !v.empty() && end && *end == 0;
		if (k == "app") {
			size_t bar = v.find_last_of('|');
			if (bar != std::string::npos && bar > 0 && bar + 1 < v.size()) {
				setAppRule(s, v.substr(0, bar), v[bar + 1] == '1');
				known++;
			}
			continue;
		}
		if (!isNum) continue;
		known++;
		if (k == "global") s.globalOn = n != 0;
		else if (k == "ver") ver = static_cast<int>(n);
		else if (k == "pin") s.pin = static_cast<int>(n);
		else if (k == "bg") s.bgAlpha = static_cast<int>(n);
		else if (k == "closeToTray") s.closeToTray = n != 0;
		else if (k == "defaultShow") s.defaultShow = n != 0;
		else if (k == "locked") { if (ver >= 2) s.locked = n != 0; }
		else if (k == "bars") { if (ver >= 2) s.bars = n != 0; }
		else if (k == "statusColors") s.statusColors = n != 0;
		else if (k == "theme") s.theme = static_cast<int>(n);
		else if (k == "accent") s.accent = static_cast<int>(n);
		else if (k == "opacity") s.opacity = static_cast<int>(n);
		else if (k == "scale") s.scale = static_cast<int>(n);
		else if (k == "radius") s.radius = static_cast<int>(n);
		else if (k == "font") { if (ver >= 2) s.font = static_cast<int>(n); }
		else if (k == "interval") s.interval = static_cast<int>(n);
		else if (k == "x" || k == "y") { if (k == "x") s.posX = static_cast<int>(n); else s.posY = static_cast<int>(n); }
		else if (k == "__x") s.posX = static_cast<int>(n);
		else if (k == "y") s.posY = static_cast<int>(n);
		else if (k == "metrics" && ver < 2) { /* old layout: keep new defaults */ }
		else if (k == "metrics") s.metrics = static_cast<unsigned>(strtoul(v.c_str(), NULL, 10));
		else known--;
	}
	clampSettings(s);
	return known;
}

/* ------------------------------------------------------------------ */
/* FPS calculation from present-call timestamps                        */
/* ------------------------------------------------------------------ */

class FpsCalc {
public:
	/* t = timestamp in seconds (monotonic) of one Present() call of process pid */
	void add(unsigned pid, double t) {
		std::deque<double> &q = data_[pid];
		q.push_back(t);
		while (q.size() > 1 && q.back() - q.front() > 6.0) q.pop_front();
		while (q.size() > 2000) q.pop_front();
	}

	/* fps over the last second of data (ending at the newest frame).
	 * Returns false when the process produced no frame in the last `staleSec`. */
	bool query(unsigned pid, double now, double &fps, double &frameMs, double staleSec = 2.5) const {
		std::map<unsigned, std::deque<double> >::const_iterator it = data_.find(pid);
		if (it == data_.end() || it->second.size() < 2) return false;
		const std::deque<double> &q = it->second;
		double newest = q.back();
		if (now - newest > staleSec) return false;
		size_t i = q.size() - 1;
		while (i > 0 && newest - q[i - 1] <= 1.0) i--;
		size_t frames = q.size() - 1 - i; /* intervals inside the window */
		if (frames == 0) return false;
		double span = newest - q[i];
		if (span <= 0.0) return false;
		fps = static_cast<double>(frames) / span;
		frameMs = 1000.0 * span / static_cast<double>(frames);
		return true;
	}

	/* forget processes that have been silent for more than `olderThan` seconds */
	void prune(double now, double olderThan = 10.0) {
		for (std::map<unsigned, std::deque<double> >::iterator it = data_.begin(); it != data_.end();) {
			if (it->second.empty() || now - it->second.back() > olderThan) data_.erase(it++);
			else ++it;
		}
	}

	size_t tracked() const { return data_.size(); }

	std::vector<unsigned> pids() const {
		std::vector<unsigned> v;
		for (std::map<unsigned, std::deque<double> >::const_iterator it = data_.begin(); it != data_.end(); ++it) v.push_back(it->first);
		return v;
	}

private:
	std::map<unsigned, std::deque<double> > data_;
};

} // namespace vk

#endif
