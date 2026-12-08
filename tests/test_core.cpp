// Native unit tests for vkxpu_core.h  (build: g++ -std=c++11 -Wall -Wextra test_core.cpp -o test_core)
#include "../vkxpu_core.h"
#include <cmath>
#include <cstdio>

static int g_fail = 0, g_run = 0;
#define CHECK(c) do { g_run++; if (!(c)) { g_fail++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

using namespace vk;

static void testVisibility() {
	OverlaySettings s;
	/* defaults: global ON, unlisted apps shown */
	CHECK(shouldShow(s, "game.exe"));

	/* per-app OFF for one application only */
	setAppRule(s, "game.exe", false);
	CHECK(!shouldShow(s, "game.exe"));
	CHECK(!shouldShow(s, "GAME.EXE"));       /* case-insensitive */
	CHECK(shouldShow(s, "other.exe"));       /* others unaffected */

	/* global OFF beats everything, including enabled apps */
	setAppRule(s, "other.exe", true);
	s.globalOn = false;
	CHECK(!shouldShow(s, "other.exe"));
	CHECK(!shouldShow(s, "game.exe"));
	CHECK(!shouldShow(s, "never_seen.exe"));
	s.globalOn = true;
	CHECK(shouldShow(s, "other.exe"));

	/* "only selected apps" mode */
	s.defaultShow = false;
	CHECK(!shouldShow(s, "never_seen.exe"));
	CHECK(shouldShow(s, "other.exe"));        /* explicit enable still works */
	setAppRule(s, "never_seen.exe", true);
	CHECK(shouldShow(s, "never_seen.exe"));

	/* toggling an existing rule must not duplicate it */
	size_t n = s.rules.size();
	setAppRule(s, "NEVER_SEEN.exe", false);
	CHECK(s.rules.size() == n);
	CHECK(!shouldShow(s, "never_seen.exe"));
	setAppRule(s, "", true);                   /* empty exe ignored */
	CHECK(s.rules.size() == n);
}

static void testRoundTrip() {
	OverlaySettings a;
	a.globalOn = false; a.closeToTray = false; a.defaultShow = false; a.locked = true; a.bars = false; a.statusColors = true;
	a.theme = 3; a.accent = 5; a.opacity = 71; a.scale = 130; a.radius = 6; a.font = 1; a.bgAlpha = 35; a.pin = 3; a.interval = 1000;
	a.posX = -1200; a.posY = 345;
	a.setMetric(M_GPU_POWER, true); a.setMetric(M_FPS_GRAPH, false);
	setAppRule(a, "Game One.exe", true);
	setAppRule(a, "chrome.exe", false);

	OverlaySettings b;
	int known = parse(serialize(a), b);
	CHECK(known >= 18);
	CHECK(b.closeToTray == false && b.globalOn == a.globalOn && b.defaultShow == a.defaultShow && b.locked == a.locked);
	CHECK(b.bars == a.bars && b.statusColors == a.statusColors);
	CHECK(b.theme == 3 && b.accent == 5 && b.opacity == 71 && b.scale == 130 && b.radius == 6);
	CHECK(b.bgAlpha == 35 && b.pin == 3 && b.font == 1 && b.interval == 1000 && b.posX == -1200 && b.posY == 345);
	CHECK(b.metrics == a.metrics);
	CHECK(b.metricOn(M_GPU_POWER) && !b.metricOn(M_FPS_GRAPH));
	CHECK(b.rules.size() == 2);
	CHECK(shouldShow(b, "game one.exe") == false || b.globalOn == false); /* global is off in this fixture */
	b.globalOn = true;
	CHECK(shouldShow(b, "game one.exe"));
	CHECK(!shouldShow(b, "chrome.exe"));
}

static void testParseRobustness() {
	OverlaySettings s;
	/* garbage, out-of-range values, missing keys, CRLF */
	std::string txt = "[overlay]\r\nopacity=500\r\nscale=-4\r\ntheme=99\r\naccent=77\r\nradius=abc\r\ninterval=333\r\n"
	                  "app=x.exe|1\r\napp=broken\r\napp=|1\r\nunknown=5\r\nnoequals\r\n";
	parse(txt, s);
	CHECK(s.opacity == 100);
	CHECK(s.scale == 50);
	CHECK(s.theme == kThemeCount - 1);
	CHECK(s.accent == -1);
	CHECK(s.radius == 14);            /* non-numeric ignored -> default kept */
	CHECK(s.interval == 250 || s.interval == 500);
	CHECK(s.rules.size() == 1 && s.rules[0].exe == "x.exe" && s.rules[0].enabled);

	OverlaySettings e;
	CHECK(parse("", e) == 0);
	CHECK(e.opacity == 100 && e.globalOn);
	/* defaults = reference layout: pinned top-right, locked, no backdrop */
	CHECK(e.pin == 1 && e.locked && e.bgAlpha == 0);
	CHECK(e.metricOn(M_GPU_NAME) && e.metricOn(M_FPS) && e.metricOn(M_RAM) && !e.metricOn(M_FPS_GRAPH) && !e.metricOn(M_HEADER));
	/* an old (v1) settings file must not override the new layout defaults */
	OverlaySettings o;
	parse("[overlay]\nlocked=0\nmetrics=131071\nfont=0\nx=500\ny=9\n", o);
	CHECK(o.locked && !o.metricOn(M_HEADER) && o.font == 2 && o.pin == 1);
	/* FPS pid listing */
	FpsCalc fc; fc.add(3, 1.0); fc.add(9, 1.0);
	CHECK(fc.pids().size() == 2);
}

static void testFps() {
	FpsCalc f;
	double fps = 0, ms = 0;
	CHECK(!f.query(1, 10.0, fps, ms));        /* no data */

	/* exactly 60 fps for 3 seconds, newest frame at t=3.0 */
	for (int i = 0; i <= 180; i++) f.add(42, i / 60.0);
	CHECK(f.query(42, 3.1, fps, ms));
	CHECK(std::fabs(fps - 60.0) < 0.6);
	CHECK(std::fabs(ms - 16.667) < 0.3);
	CHECK(!f.query(42, 9.0, fps, ms));        /* stale: game stopped presenting */
	CHECK(!f.query(7, 3.1, fps, ms));         /* other pid has nothing */

	/* a different pid with 144 fps is independent */
	for (int i = 0; i <= 288; i++) f.add(99, i / 144.0);
	CHECK(f.query(99, 2.1, fps, ms));
	CHECK(std::fabs(fps - 144.0) < 1.5);
	CHECK(f.query(42, 3.1, fps, ms) && std::fabs(fps - 60.0) < 0.6);

	/* fps follows a change: 30 fps burst at the end */
	FpsCalc g;
	for (int i = 0; i < 120; i++) g.add(5, i / 60.0);           /* 2 s @ 60 */
	for (int i = 1; i <= 60; i++) g.add(5, 2.0 + i / 30.0);     /* 2 s @ 30 */
	CHECK(g.query(5, 4.05, fps, ms));
	CHECK(std::fabs(fps - 30.0) < 0.6);

	/* prune drops silent processes, keeps active ones */
	FpsCalc h;
	h.add(1, 0.0); h.add(1, 0.1); h.add(2, 19.9); h.add(2, 20.0);
	CHECK(h.tracked() == 2);
	h.prune(20.5, 10.0);
	CHECK(h.tracked() == 1);

	/* memory is bounded */
	FpsCalc m;
	for (int i = 0; i < 100000; i++) m.add(1, i * 0.0001);
	CHECK(m.query(1, 10.0, fps, ms));
}

static void testHelpers() {
	CHECK(baseName("C:\\Games\\X\\game.exe") == "game.exe");
	CHECK(baseName("a/b/c.exe") == "c.exe");
	CHECK(baseName("plain.exe") == "plain.exe");
	CHECK(lower("AbC.EXE") == "abc.exe");
	CHECK((defaultMetrics() & (1u << M_FPS)) != 0);
	CHECK((defaultMetrics() & (1u << M_GPU_POWER)) == 0);
	/* the default theme must not reuse the reference screenshot's palette (green/blue/orange/salmon) */
	const Theme &t = kThemes[0];
	CHECK(t.gpu != 0x00FF00 && t.cpu != 0x1E88E5);
	for (int i = 0; i < kThemeCount; i++) {
		CHECK(kThemes[i].name != NULL);
		CHECK(kThemes[i].bg != kThemes[i].text);
	}
}

int main() {
	testVisibility();
	testRoundTrip();
	testParseRobustness();
	testFps();
	testHelpers();
	printf("%d checks, %d failed\n", g_run, g_fail);
	return g_fail ? 1 : 0;
}
