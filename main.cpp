/*
 * VK-XPU 2.0 - modern CPU / system information tool with a floating performance overlay
 * (pure Win32 + GDI, no external dependencies)
 *
 * Tabs: CPU | Features | Mainboard | Memory | Graphics | Storage | Network | System | Bench | Overlay | About
 *
 * Files (same folder): main.cpp, vkxpu_core.h, vkxpu_sensors.h, vkxpu_overlay.h, app.rc, app.ico
 *
 * Build (MinGW / Dev-C++ / TDM-GCC 64-bit):  see build.bat
 *   windres app.rc -O coff -o app_res.o
 *   g++ -std=c++14 -O2 main.cpp app_res.o -o VK-XPU.exe -mwindows -static -lgdi32 -liphlpapi -ladvapi32 -lshell32
 *
 * Optional: add -DVKXPU_NO_ETW to compile out FPS capture (everything else keeps working).
 */

#define _WIN32_WINNT 0x0601
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <windows.h>
#include <winioctl.h>
#include <iphlpapi.h>
#include <shellapi.h>
#include <shlobj.h>
#ifndef VKXPU_NO_ETW
#include <evntrace.h>
#include <evntcons.h>
#endif

#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "vkxpu_core.h"

#ifdef _MSC_VER
#include <intrin.h>
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "ws2_32.lib")
#pragma warning(disable : 4996)
#else
#include <cpuid.h>
#endif

#define IDI_APPICON 1

namespace {

/* ------------------------------------------------------------------ */
/* Theme                                                               */
/* ------------------------------------------------------------------ */

namespace col {
const COLORREF bg      = RGB(14, 16, 25);
const COLORREF header  = RGB(21, 24, 37);
const COLORREF line    = RGB(38, 44, 64);
const COLORREF card    = RGB(26, 30, 45);
const COLORREF cardAlt = RGB(31, 36, 54);
const COLORREF text    = RGB(228, 231, 240);
const COLORREF dim     = RGB(134, 141, 165);
const COLORREF off     = RGB(88, 95, 118);
const COLORREF accent  = RGB(176, 132, 252);
const COLORREF accentD = RGB(58, 40, 98);
const COLORREF green   = RGB(74, 222, 128);
const COLORREF amber   = RGB(251, 191, 36);
const COLORREF red     = RGB(248, 113, 113);
const COLORREF track   = RGB(42, 48, 70);
} // namespace col

COLORREF loadColor(double pct) {
	if (pct < 50.0) return col::green;
	if (pct < 80.0) return col::amber;
	return col::red;
}

/* ------------------------------------------------------------------ */
/* Utilities                                                           */
/* ------------------------------------------------------------------ */

std::string fmt(const char *f, ...) {
	char buf[512];
	va_list ap;
	va_start(ap, f);
	vsnprintf(buf, sizeof(buf), f, ap);
	va_end(ap);
	return buf;
}

std::string trim(const std::string &s) {
	size_t b = s.find_first_not_of(" \t\r\n");
	if (b == std::string::npos) return "";
	size_t e = s.find_last_not_of(" \t\r\n");
	return s.substr(b, e - b + 1);
}

std::string humanBytes(double b) {
	static const char *u[] = {"B", "KB", "MB", "GB", "TB", "PB"};
	int i = 0;
	while (b >= 1024.0 && i < 5) { b /= 1024.0; i++; }
	if (i == 0) return fmt("%.0f B", b);
	return fmt("%.2f %s", b, u[i]);
}

std::string fromWide(const wchar_t *w) {
	char b[260];
	int n = WideCharToMultiByte(CP_ACP, 0, w, -1, b, sizeof(b), NULL, NULL);
	if (n <= 0) return "";
	b[sizeof(b) - 1] = 0;
	return b;
}

bool meaningful(const std::string &s) {
	if (s.empty()) return false;
	if (s == "Unknown" || s == "Not Specified" || s == "None" || s == "Undefined" ||
		s == "To Be Filled By O.E.M." || s == "Default string" || s == "System Product Name")
		return false;
	bool allZero = true;
	for (size_t i = 0; i < s.size(); i++)
		if (s[i] != '0' && s[i] != ' ') { allZero = false; break; }
	return !allZero;
}

/* ---- registry helpers (always the 64-bit view) ---- */

std::string regStr(HKEY root, const char *path, const char *name) {
	HKEY k;
	std::string out;
	if (RegOpenKeyExA(root, path, 0, KEY_READ | KEY_WOW64_64KEY, &k) != ERROR_SUCCESS) return out;
	char buf[512];
	DWORD sz = sizeof(buf) - 1, type = 0;
	memset(buf, 0, sizeof(buf));
	if (RegQueryValueExA(k, name, NULL, &type, reinterpret_cast<LPBYTE>(buf), &sz) == ERROR_SUCCESS &&
		(type == REG_SZ || type == REG_EXPAND_SZ))
		out = trim(buf);
	RegCloseKey(k);
	return out;
}

bool regU64(HKEY root, const char *path, const char *name, ULONGLONG &out) {
	HKEY k;
	bool ok = false;
	if (RegOpenKeyExA(root, path, 0, KEY_READ | KEY_WOW64_64KEY, &k) != ERROR_SUCCESS) return false;
	ULONGLONG v = 0;
	DWORD sz = sizeof(v), type = 0;
	if (RegQueryValueExA(k, name, NULL, &type, reinterpret_cast<LPBYTE>(&v), &sz) == ERROR_SUCCESS &&
		(sz == 4 || sz == 8)) {
		if (sz == 4) v &= 0xFFFFFFFFull;
		out = v;
		ok = true;
	}
	RegCloseKey(k);
	return ok;
}

/* Older MinGW headers don't declare these; define our own copies. */
struct XProcessorPowerInfo {
	ULONG Number;
	ULONG MaxMhz;
	ULONG CurrentMhz;
	ULONG MhzLimit;
	ULONG MaxIdleState;
	ULONG CurrentIdleState;
};
const int kProcessorInformationLevel = 11;

struct XSysProcPerf { /* SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION, always 48 bytes */
	ULONGLONG idle, kernel, user, dpc, interrupt;
	ULONG intCount;
	ULONG pad;
};

struct XPerfInfo { /* PERFORMANCE_INFORMATION */
	DWORD cb;
	SIZE_T commitTotal, commitLimit, commitPeak, physTotal, physAvail, sysCache;
	SIZE_T kernelTotal, kernelPaged, kernelNonpaged, pageSize;
	DWORD handleCount, processCount, threadCount;
};

struct XSeekPenalty {
	DWORD Version;
	DWORD Size;
	BOOLEAN IncursSeekPenalty;
};

/* ------------------------------------------------------------------ */
/* CPUID                                                               */
/* ------------------------------------------------------------------ */

using Regs = std::array<unsigned, 4>; /* EAX, EBX, ECX, EDX */

Regs cpuid(unsigned leaf, unsigned sub = 0) {
	Regs r = {{0, 0, 0, 0}};
#ifdef _MSC_VER
	__cpuidex(reinterpret_cast<int *>(r.data()), static_cast<int>(leaf), static_cast<int>(sub));
#else
	__cpuid_count(leaf, sub, r[0], r[1], r[2], r[3]);
#endif
	return r;
}

class CpuId {
public:
	CpuId() {
		maxLeaf_ = cpuid(0)[0];
		leaf1_ = cpuid(1);
		if (maxLeaf_ >= 7) leaf7_ = cpuid(7);
		if (cpuid(0x80000000u)[0] >= 0x80000001u) ext1_ = cpuid(0x80000001u);
	}

	std::string vendor() const {
		Regs r = cpuid(0);
		char v[13];
		memcpy(v + 0, &r[1], 4);
		memcpy(v + 4, &r[3], 4);
		memcpy(v + 8, &r[2], 4);
		v[12] = 0;
		return v;
	}

	std::string brand() const {
		if (cpuid(0x80000000u)[0] < 0x80000004u) return "Unknown processor";
		char b[49] = {};
		for (unsigned i = 0; i < 3; i++) {
			Regs r = cpuid(0x80000002u + i);
			memcpy(b + i * 16, r.data(), 16);
		}
		std::string s(b);
		size_t p = s.find_first_not_of(' ');
		return p == std::string::npos ? "Unknown processor" : s.substr(p);
	}

	unsigned maxLeaf() const { return maxLeaf_; }
	unsigned stepping() const { return leaf1_[0] & 0xF; }

	unsigned family() const {
		unsigned base = (leaf1_[0] >> 8) & 0xF;
		return base == 0xF ? base + ((leaf1_[0] >> 20) & 0xFF) : base;
	}

	unsigned model() const {
		unsigned base = (leaf1_[0] >> 8) & 0xF;
		unsigned m = (leaf1_[0] >> 4) & 0xF;
		if (base == 0x6 || base == 0xF) m |= ((leaf1_[0] >> 16) & 0xF) << 4;
		return m;
	}

	/* reg: 0 = leaf1 EDX, 1 = leaf1 ECX, 2 = leaf7 EBX, 3 = ext1 ECX, 4 = ext1 EDX */
	bool has(int reg, int bit) const {
		unsigned v;
		switch (reg) {
			case 0: v = leaf1_[3]; break;
			case 1: v = leaf1_[2]; break;
			case 2: v = leaf7_[1]; break;
			case 3: v = ext1_[2]; break;
			default: v = ext1_[3]; break;
		}
		return ((v >> bit) & 1) != 0;
	}

private:
	unsigned maxLeaf_ = 0;
	Regs leaf1_ = {{0, 0, 0, 0}};
	Regs leaf7_ = {{0, 0, 0, 0}};
	Regs ext1_ = {{0, 0, 0, 0}};
};

struct Feature {
	int reg;
	int bit;
	const char *name;
};

const Feature kFeatures[] = {
	/* leaf 1 EDX */
	{0, 0, "FPU"},        {0, 3, "PSE"},        {0, 4, "TSC"},        {0, 5, "MSR"},
	{0, 6, "PAE"},        {0, 7, "MCE"},        {0, 8, "CX8"},        {0, 9, "APIC"},
	{0, 11, "SEP"},       {0, 12, "MTRR"},      {0, 13, "PGE"},       {0, 14, "MCA"},
	{0, 15, "CMOV"},      {0, 16, "PAT"},       {0, 17, "PSE-36"},    {0, 19, "CLFLUSH"},
	{0, 23, "MMX"},       {0, 24, "FXSR"},      {0, 25, "SSE"},       {0, 26, "SSE2"},
	{0, 28, "Hyper-Threading"},
	/* leaf 1 ECX */
	{1, 0, "SSE3"},       {1, 1, "PCLMULQDQ"},  {1, 3, "MONITOR"},    {1, 5, "VT-x"},
	{1, 6, "SMX (TXT)"},  {1, 7, "EIST"},       {1, 8, "TM2"},        {1, 9, "SSSE3"},
	{1, 12, "FMA3"},      {1, 13, "CMPXCHG16B"},{1, 17, "PCID"},      {1, 19, "SSE4.1"},
	{1, 20, "SSE4.2"},    {1, 21, "x2APIC"},    {1, 22, "MOVBE"},     {1, 23, "POPCNT"},
	{1, 24, "TSC-Deadline"}, {1, 25, "AES-NI"}, {1, 26, "XSAVE"},     {1, 27, "OSXSAVE"},
	{1, 28, "AVX"},       {1, 29, "F16C"},      {1, 30, "RDRAND"},    {1, 31, "Hypervisor"},
	/* leaf 7 EBX */
	{2, 0, "FSGSBASE"},   {2, 3, "BMI1"},       {2, 4, "HLE"},        {2, 5, "AVX2"},
	{2, 7, "SMEP"},       {2, 8, "BMI2"},       {2, 9, "ERMS"},       {2, 10, "INVPCID"},
	{2, 11, "RTM"},       {2, 16, "AVX-512F"},  {2, 17, "AVX-512DQ"}, {2, 18, "RDSEED"},
	{2, 19, "ADX"},       {2, 20, "SMAP"},      {2, 21, "AVX-512IFMA"}, {2, 23, "CLFLUSHOPT"},
	{2, 24, "CLWB"},      {2, 28, "AVX-512CD"}, {2, 29, "SHA"},       {2, 30, "AVX-512BW"},
	{2, 31, "AVX-512VL"},
	/* extended leaf 0x80000001 */
	{3, 0, "LAHF64"},     {3, 5, "LZCNT"},      {3, 6, "SSE4a"},      {3, 8, "PREFETCHW"},
	{3, 11, "XOP"},       {3, 16, "FMA4"},
	{4, 11, "SYSCALL"},   {4, 20, "NX"},        {4, 26, "1GB Pages"}, {4, 27, "RDTSCP"},
	{4, 29, "x86-64"},
};

/* ------------------------------------------------------------------ */
/* Topology                                                            */
/* ------------------------------------------------------------------ */

typedef std::vector<std::pair<std::string, std::string> > Pairs;

class Topology {
public:
	Topology() {
		DWORD len = 0;
		GetLogicalProcessorInformation(NULL, &len);
		if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || len == 0) return;
		info_.resize(len / sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION));
		if (!GetLogicalProcessorInformation(&info_[0], &len)) info_.clear();
	}

	int count(LOGICAL_PROCESSOR_RELATIONSHIP rel) const {
		int n = 0;
		for (size_t i = 0; i < info_.size(); i++)
			if (info_[i].Relationship == rel) n++;
		return n;
	}

	int cores() const { return count(RelationProcessorCore); }
	int packages() const { int n = count(RelationProcessorPackage); return n ? n : 1; }

	static int threads() {
		SYSTEM_INFO si;
		GetSystemInfo(&si);
		return static_cast<int>(si.dwNumberOfProcessors);
	}

	Pairs caches() const {
		struct Entry { int assoc; int line; int count; };
		typedef std::tuple<int, int, DWORD> Key; /* level, type, size */
		std::map<Key, Entry> m;
		for (size_t i = 0; i < info_.size(); i++) {
			if (info_[i].Relationship != RelationCache) continue;
			const CACHE_DESCRIPTOR &c = info_[i].Cache;
			Key k(c.Level, static_cast<int>(c.Type), c.Size);
			std::map<Key, Entry>::iterator it = m.find(k);
			if (it == m.end()) {
				Entry e = {c.Associativity, c.LineSize, 1};
				m[k] = e;
			} else {
				it->second.count++;
			}
		}
		static const char *names[] = {"Unified", "Instruction", "Data", "Trace"};
		Pairs rows;
		for (std::map<Key, Entry>::iterator it = m.begin(); it != m.end(); ++it) {
			int level = std::get<0>(it->first);
			int type = std::get<1>(it->first);
			DWORD size = std::get<2>(it->first);
			if (type < 0 || type > 3) type = 0;
			std::string sz = size >= 1024u * 1024u
				? fmt("%.1f MB", size / (1024.0 * 1024.0))
				: fmt("%lu KB", static_cast<unsigned long>(size / 1024));
			rows.push_back(std::make_pair(fmt("L%d %s", level, names[type]),
				fmt("%d x %s   |   %d-way   |   %d B line", it->second.count, sz.c_str(),
					it->second.assoc, it->second.line)));
		}
		if (rows.empty()) rows.push_back(std::make_pair(std::string("Cache"), std::string("No information available")));
		return rows;
	}

private:
	std::vector<SYSTEM_LOGICAL_PROCESSOR_INFORMATION> info_;
};

typedef LONG(WINAPI *NtQuerySysInfoFn)(ULONG, PVOID, ULONG, PULONG);

class CpuLoad {
public:
	CpuLoad() : pIdle_(0), pKernel_(0), pUser_(0), nq_(NULL) {
		HMODULE nt = GetModuleHandleA("ntdll.dll");
		if (nt) nq_ = reinterpret_cast<NtQuerySysInfoFn>(
			reinterpret_cast<void *>(GetProcAddress(nt, "NtQuerySystemInformation")));
		n_ = Topology::threads();
		prev_.assign(n_, XSysProcPerf());
		cores_.assign(n_, 0.0);
		sample();
	}

	double sample() {
		sampleCores();
		FILETIME fi, fk, fu;
		if (!GetSystemTimes(&fi, &fk, &fu)) return 0.0;
		ULONGLONG idle = u64(fi), kernel = u64(fk), user = u64(fu);
		ULONGLONG dTotal = (kernel - pKernel_) + (user - pUser_);
		ULONGLONG dIdle = idle - pIdle_;
		pIdle_ = idle; pKernel_ = kernel; pUser_ = user;
		if (dTotal == 0) return 0.0;
		return 100.0 * static_cast<double>(dTotal - dIdle) / static_cast<double>(dTotal);
	}

	const std::vector<double> &cores() const { return cores_; }

private:
	void sampleCores() {
		if (!nq_ || n_ <= 0) return;
		std::vector<XSysProcPerf> cur(n_);
		ULONG ret = 0;
		if (nq_(8 /* SystemProcessorPerformanceInformation */, &cur[0],
				static_cast<ULONG>(cur.size() * sizeof(cur[0])), &ret) != 0) return;
		for (int i = 0; i < n_; i++) {
			ULONGLONG dk = cur[i].kernel - prev_[i].kernel;
			ULONGLONG du = cur[i].user - prev_[i].user;
			ULONGLONG di = cur[i].idle - prev_[i].idle;
			ULONGLONG tot = dk + du;
			double v = tot ? 100.0 * static_cast<double>(tot - std::min(tot, di)) / static_cast<double>(tot) : 0.0;
			cores_[i] = std::max(0.0, std::min(100.0, v));
		}
		prev_ = cur;
	}

	static ULONGLONG u64(const FILETIME &f) {
		return (static_cast<ULONGLONG>(f.dwHighDateTime) << 32) | f.dwLowDateTime;
	}
	ULONGLONG pIdle_, pKernel_, pUser_;
	NtQuerySysInfoFn nq_;
	int n_;
	std::vector<XSysProcPerf> prev_;
	std::vector<double> cores_;
};

DWORD nominalMHz() {
	HKEY k;
	DWORD v = 0, sz = sizeof(v), type = 0;
	if (RegOpenKeyExA(HKEY_LOCAL_MACHINE,
			"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", 0, KEY_READ, &k) == ERROR_SUCCESS) {
		if (RegQueryValueExA(k, "~MHz", NULL, &type, reinterpret_cast<LPBYTE>(&v), &sz) != ERROR_SUCCESS)
			v = 0;
		RegCloseKey(k);
	}
	return v;
}

/* ------------------------------------------------------------------ */
/* SMBIOS (RAM modules)                                                */
/* ------------------------------------------------------------------ */

struct MemModule {
	std::string locator, bank, type, form, manuf, part, serial;
	ULONGLONG sizeMB;
	unsigned speed, confSpeed;
	MemModule() : sizeMB(0), speed(0), confSpeed(0) {}
};

struct MemInfo {
	std::vector<MemModule> modules;
	int totalSlots;
	MemInfo() : totalSlots(0) {}
};

std::string smStr(const BYTE *strs, const BYTE *end, int idx) {
	if (idx <= 0) return "";
	const BYTE *p = strs;
	for (int i = 1; p < end; i++) {
		size_t n = 0;
		while (p + n < end && p[n]) n++;
		if (i == idx) return trim(std::string(reinterpret_cast<const char *>(p), n));
		p += n + 1;
	}
	return "";
}

const char *memTypeName(int t) {
	switch (t) {
		case 0x12: return "DDR";
		case 0x13: return "DDR2";
		case 0x18: return "DDR3";
		case 0x1A: return "DDR4";
		case 0x1B: return "LPDDR";
		case 0x1C: return "LPDDR2";
		case 0x1D: return "LPDDR3";
		case 0x1E: return "LPDDR4";
		case 0x22: return "DDR5";
		case 0x23: return "LPDDR5";
	}
	return "Unknown";
}

const char *formName(int f) {
	switch (f) {
		case 0x09: return "DIMM";
		case 0x0A: return "TSOP";
		case 0x0B: return "Row of chips";
		case 0x0C: return "RIMM";
		case 0x0D: return "SODIMM";
		case 0x0E: return "SRIMM";
		case 0x0F: return "FB-DIMM";
	}
	return "Other";
}

const MemInfo &memInfo() {
	static bool done = false;
	static MemInfo mi;
	if (done) return mi;
	done = true;

	typedef UINT(WINAPI * Fn)(DWORD, DWORD, PVOID, DWORD);
	HMODULE k = GetModuleHandleA("kernel32.dll");
	if (!k) return mi;
	Fn f = reinterpret_cast<Fn>(reinterpret_cast<void *>(GetProcAddress(k, "GetSystemFirmwareTable")));
	if (!f) return mi;
	UINT sz = f(0x52534D42u /* 'RSMB' */, 0, NULL, 0);
	if (sz < 8) return mi;
	std::vector<BYTE> buf(sz);
	if (f(0x52534D42u, 0, &buf[0], sz) != sz) return mi;

	DWORD len;
	memcpy(&len, &buf[4], 4);
	if (len > sz - 8) len = sz - 8;
	const BYTE *p = &buf[8];
	const BYTE *end = p + len;

	while (p + 4 <= end) {
		BYTE type = p[0], l = p[1];
		if (l < 4 || p + l > end) break;
		const BYTE *strs = p + l;
		const BYTE *q = strs;
		while (q + 1 < end && !(q[0] == 0 && q[1] == 0)) q++;
		const BYTE *next = q + 2;
		if (type == 127) break;

		if (type == 16 && l >= 0x0F) { /* physical memory array */
			WORD slots;
			memcpy(&slots, p + 0x0D, 2);
			mi.totalSlots += slots;
		}
		if (type == 17 && l >= 0x1B) { /* memory device */
			WORD size;
			memcpy(&size, p + 0x0C, 2);
			ULONGLONG mb = 0;
			if (size == 0xFFFF || size == 0) {
				mb = 0;
			} else if (size == 0x7FFF && l >= 0x20) {
				DWORD ext;
				memcpy(&ext, p + 0x1C, 4);
				mb = ext & 0x7FFFFFFFu;
			} else if (size & 0x8000) {
				mb = (size & 0x7FFF) / 1024;
			} else {
				mb = size;
			}
			if (mb > 0) {
				MemModule m;
				m.sizeMB = mb;
				m.form = formName(p[0x0E]);
				m.locator = smStr(strs, end, p[0x10]);
				m.bank = smStr(strs, end, p[0x11]);
				m.type = memTypeName(p[0x12]);
				WORD sp;
				memcpy(&sp, p + 0x15, 2);
				m.speed = sp;
				m.manuf = smStr(strs, end, p[0x17]);
				m.serial = smStr(strs, end, p[0x18]);
				m.part = smStr(strs, end, p[0x1A]);
				if (l >= 0x22) {
					WORD cs;
					memcpy(&cs, p + 0x20, 2);
					m.confSpeed = cs;
				}
				mi.modules.push_back(m);
			}
		}
		p = next;
	}
	return mi;
}

/* ------------------------------------------------------------------ */
/* SMBIOS (system / mainboard / BIOS identification)                   */
/* ------------------------------------------------------------------ */

struct BoardInfo {
	std::string sysManuf, sysProduct, sysVersion, sysSerial, sysUuid, chassis;
	std::string boardManuf, boardProduct, boardVersion, boardSerial;
	std::string biosVendor, biosVersion, biosDate, smbios;
	ULONGLONG romKB;
	BoardInfo() : romKB(0) {}
};

const char *chassisName(int t) {
	switch (t) {
		case 3: return "Desktop";
		case 4: return "Low-profile desktop";
		case 6: return "Mini tower";
		case 7: return "Tower";
		case 8: return "Portable";
		case 9: return "Laptop";
		case 10: return "Notebook";
		case 13: return "All-in-one";
		case 14: return "Sub-notebook";
		case 23: return "Rack-mount server";
		case 30: return "Tablet";
		case 31: return "Convertible";
		case 32: return "Detachable";
		case 35: return "Mini PC";
		case 36: return "Stick PC";
	}
	return "";
}

const BoardInfo &boardInfo() {
	static bool done = false;
	static BoardInfo bi;
	if (done) return bi;
	done = true;

	typedef UINT(WINAPI * Fn)(DWORD, DWORD, PVOID, DWORD);
	HMODULE k = GetModuleHandleA("kernel32.dll");
	if (!k) return bi;
	Fn f = reinterpret_cast<Fn>(reinterpret_cast<void *>(GetProcAddress(k, "GetSystemFirmwareTable")));
	if (!f) return bi;
	UINT sz = f(0x52534D42u /* 'RSMB' */, 0, NULL, 0);
	if (sz < 8) return bi;
	std::vector<BYTE> buf(sz);
	if (f(0x52534D42u, 0, &buf[0], sz) != sz) return bi;
	bi.smbios = fmt("%u.%u", static_cast<unsigned>(buf[1]), static_cast<unsigned>(buf[2]));

	DWORD len;
	memcpy(&len, &buf[4], 4);
	if (len > sz - 8) len = sz - 8;
	const BYTE *p = &buf[8];
	const BYTE *end = p + len;
	bool haveSys = false, haveBoard = false, haveBios = false, haveChassis = false;

	while (p + 4 <= end) {
		BYTE type = p[0], l = p[1];
		if (l < 4 || p + l > end) break;
		const BYTE *strs = p + l;
		const BYTE *q = strs;
		while (q + 1 < end && !(q[0] == 0 && q[1] == 0)) q++;
		const BYTE *next = q + 2;
		if (type == 127) break;

		if (type == 0 && l >= 0x12 && !haveBios) { /* BIOS information */
			haveBios = true;
			bi.biosVendor = smStr(strs, end, p[4]);
			bi.biosVersion = smStr(strs, end, p[5]);
			bi.biosDate = smStr(strs, end, p[8]);
			bi.romKB = (static_cast<ULONGLONG>(p[9]) + 1) * 64;
		} else if (type == 1 && l >= 0x08 && !haveSys) { /* system information */
			haveSys = true;
			bi.sysManuf = smStr(strs, end, p[4]);
			bi.sysProduct = smStr(strs, end, p[5]);
			bi.sysVersion = smStr(strs, end, p[6]);
			bi.sysSerial = smStr(strs, end, p[7]);
			if (l >= 0x18) {
				bool allZero = true, allFF = true;
				for (int i = 0; i < 16; i++) { if (p[8 + i] != 0) allZero = false; if (p[8 + i] != 0xFF) allFF = false; }
				if (!allZero && !allFF) {
					DWORD d1; WORD d2, d3;
					memcpy(&d1, p + 8, 4); memcpy(&d2, p + 12, 2); memcpy(&d3, p + 14, 2);
					bi.sysUuid = fmt("%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X", static_cast<unsigned long>(d1),
						d2, d3, p[16], p[17], p[18], p[19], p[20], p[21], p[22], p[23]);
				}
			}
		} else if (type == 2 && l >= 0x08 && !haveBoard) { /* baseboard */
			haveBoard = true;
			bi.boardManuf = smStr(strs, end, p[4]);
			bi.boardProduct = smStr(strs, end, p[5]);
			bi.boardVersion = smStr(strs, end, p[6]);
			bi.boardSerial = smStr(strs, end, p[7]);
		} else if (type == 3 && l >= 0x06 && !haveChassis) { /* chassis */
			haveChassis = true;
			bi.chassis = chassisName(p[5] & 0x7F);
		}
		p = next;
	}
	return bi;
}

/* ------------------------------------------------------------------ */
/* Live sensors + floating overlay                                     */
/* ------------------------------------------------------------------ */

#include "vkxpu_sensors.h"
#include "vkxpu_overlay.h"

/* ------------------------------------------------------------------ */
/* CPU benchmark (single + multi thread, 2 s each)                     */
/* ------------------------------------------------------------------ */

volatile double g_benchSink = 0.0;

struct BenchJob {
	double seconds;
	unsigned long long iters;
	unsigned seed;
};

DWORD WINAPI benchKernel(LPVOID p) {
	BenchJob *j = static_cast<BenchJob *>(p);
	unsigned long long x = 88172645463325252ull ^ (static_cast<unsigned long long>(j->seed) * 0x9E3779B97F4A7C15ull);
	unsigned long long n = 0;
	double a = 1.0, b = 0.5, sink = 0.0;
	LARGE_INTEGER f, t0, t;
	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&t0);
	for (;;) {
		for (int i = 0; i < 200000; i++) {
			x ^= x << 13; x ^= x >> 7; x ^= x << 17;
			a = a * 1.0000001 + static_cast<double>(x & 1023u) * 1e-9;
			b = b * 0.9999999 + a * 1e-10;
		}
		n += 200000;
		sink += a + b;
		QueryPerformanceCounter(&t);
		if (static_cast<double>(t.QuadPart - t0.QuadPart) / static_cast<double>(f.QuadPart) >= j->seconds) break;
	}
	g_benchSink = sink;
	j->iters = n;
	return 0;
}

class Bench {
public:
	enum State { Idle, Single, Multi, Done };
	Bench() : state_(Idle), single_(0.0), multi_(0.0), threads_(0), worker_(NULL) {}
	~Bench() {
		if (worker_) {
			WaitForSingleObject(worker_, 6000);
			CloseHandle(worker_);
		}
	}
	State state() const { return state_; }
	bool running() const { return state_ == Single || state_ == Multi; }
	double single() const { return single_; }
	double multi() const { return multi_; }
	int threads() const { return threads_; }

	void start() {
		if (running()) return;
		if (worker_) { CloseHandle(worker_); worker_ = NULL; }
		single_ = multi_ = 0.0;
		threads_ = std::max(1, std::min(64, Topology::threads()));
		state_ = Single;
		worker_ = CreateThread(NULL, 0, &Bench::run, this, 0, NULL);
		if (!worker_) state_ = Idle;
	}

private:
	static DWORD WINAPI run(LPVOID p) {
		Bench *b = static_cast<Bench *>(p);
		const double secs = 2.0;
		BenchJob one = {secs, 0, 1};
		benchKernel(&one);
		b->single_ = static_cast<double>(one.iters) / secs / 1e6;
		b->state_ = Multi;

		std::vector<BenchJob> jobs(b->threads_);
		std::vector<HANDLE> hs;
		for (int i = 0; i < b->threads_; i++) {
			jobs[i].seconds = secs;
			jobs[i].iters = 0;
			jobs[i].seed = static_cast<unsigned>(i + 1);
			HANDLE h = CreateThread(NULL, 0, &benchKernel, &jobs[i], 0, NULL);
			if (h) hs.push_back(h);
		}
		if (!hs.empty()) WaitForMultipleObjects(static_cast<DWORD>(hs.size()), &hs[0], TRUE, INFINITE);
		for (size_t i = 0; i < hs.size(); i++) CloseHandle(hs[i]);
		unsigned long long total = 0;
		for (size_t i = 0; i < jobs.size(); i++) total += jobs[i].iters;
		b->multi_ = static_cast<double>(total) / secs / 1e6;
		b->state_ = Done;
		return 0;
	}

	volatile State state_;
	volatile double single_, multi_;
	int threads_;
	HANDLE worker_;
};

/* ------------------------------------------------------------------ */
/* Display items                                                       */
/* ------------------------------------------------------------------ */

enum Kind { KHero, KSection, KRow, KBar, KChips,
	KMaster, KToggle, KSlider, KButtons, KChoice, KSwatches, KNote, KCorners };

struct Item {
	Kind kind;
	std::string a, b, c;
	double frac;
	COLORREF color;
	std::vector<std::string> chips;
	bool chipsOn;
	/* interactive widgets */
	int id;                         /* action id */
	std::string arg;                /* action argument (e.g. exe name) */
	bool on, enabled;               /* toggle state / widget usable */
	std::vector<std::string> opts;  /* buttons / choice labels */
	std::vector<COLORREF> sw;       /* swatch / dot colours */
	int sel;                        /* selected option / swatch */
	double lo, hi;                  /* slider range (frac = position) */
	Item() : kind(KRow), frac(0), color(col::text), chipsOn(true), id(0), on(false), enabled(true),
	         sel(0), lo(0), hi(1) {}
};

typedef std::vector<Item> Items;

Item section(const std::string &s) {
	Item i; i.kind = KSection; i.a = s; return i;
}
Item row(const std::string &k, const std::string &v, COLORREF c = col::text) {
	Item i; i.kind = KRow; i.a = k; i.b = v; i.color = c; return i;
}
Item bar(const std::string &label, const std::string &value, double frac, COLORREF c) {
	Item i; i.kind = KBar; i.a = label; i.b = value;
	i.frac = std::max(0.0, std::min(1.0, frac)); i.color = c; return i;
}
Item hero(const std::string &name, const std::string &sub, const std::string &loadText,
		double frac, COLORREF c) {
	Item i; i.kind = KHero; i.a = name; i.b = sub; i.c = loadText;
	i.frac = std::max(0.0, std::min(1.0, frac)); i.color = c; return i;
}
Item chips(const std::vector<std::string> &names, bool on) {
	Item i; i.kind = KChips; i.chips = names; i.chipsOn = on; return i;
}
Item master(const std::string &title, const std::string &status, COLORREF c, bool on, int id) {
	Item i; i.kind = KMaster; i.a = title; i.b = status; i.color = c; i.on = on; i.id = id; return i;
}
Item toggle(const std::string &label, const std::string &sub, bool on, int id, const std::string &arg = "",
		bool enabled = true) {
	Item i; i.kind = KToggle; i.a = label; i.b = sub; i.on = on; i.id = id; i.arg = arg; i.enabled = enabled; return i;
}
Item slider(const std::string &label, const std::string &valueText, double value, double lo, double hi, int id) {
	Item i; i.kind = KSlider; i.a = label; i.b = valueText; i.lo = lo; i.hi = hi; i.id = id;
	i.frac = std::max(0.0, std::min(1.0, (value - lo) / (hi - lo))); return i;
}
Item buttons(const std::vector<std::string> &opts, int id, bool enabled = true) {
	Item i; i.kind = KButtons; i.opts = opts; i.id = id; i.enabled = enabled; return i;
}
Item choice(const std::string &label, const std::vector<std::string> &opts, int sel, int id,
		const std::vector<COLORREF> &dots = std::vector<COLORREF>()) {
	Item i; i.kind = KChoice; i.a = label; i.opts = opts; i.sel = sel; i.id = id; i.sw = dots; return i;
}
Item swatches(const std::string &label, const std::vector<COLORREF> &colors, int sel, int id, bool firstIsAuto) {
	Item i; i.kind = KSwatches; i.a = label; i.sw = colors; i.sel = sel; i.id = id; i.b = firstIsAuto ? "A" : ""; return i;
}
Item corners(const std::string &label, int sel, int id) {
	Item i; i.kind = KCorners; i.a = label; i.sel = sel; i.id = id; return i;
}
Item note(const std::string &t) {
	Item i; i.kind = KNote; i.a = t; return i;
}

/* add a row only when the value is meaningful */
void rowIf(Items &r, const std::string &k, const std::string &v) {
	if (meaningful(v)) r.push_back(row(k, v));
}

/* ------------------------------------------------------------------ */
/* Info provider                                                       */
/* ------------------------------------------------------------------ */

class InfoProvider {
public:
	InfoProvider() : lastLoad_(0.0) {}

	void tick() { lastLoad_ = load_.sample(); }
	double load() const { return lastLoad_; }
	std::string brand() const { return cpu_.brand(); }

	/* ---------------- CPU ---------------- */
	Items cpu() {
		Items r;
		int n = Topology::threads();
		r.push_back(hero(cpu_.brand(),
			fmt("%s   |   %d cores / %d threads", cpu_.vendor().c_str(), topo_.cores(), n),
			fmt("%.0f%%", lastLoad_), lastLoad_ / 100.0, loadColor(lastLoad_)));

		r.push_back(section("PROCESSOR"));
		r.push_back(row("Vendor", cpu_.vendor()));
		r.push_back(row("Packages (sockets)", fmt("%d", topo_.packages())));
		r.push_back(row("Cores", fmt("%d", topo_.cores())));
		r.push_back(row("Threads", fmt("%d", n)));
		r.push_back(row("Family / Model / Stepping",
			fmt("%X / %X / %X", cpu_.family(), cpu_.model(), cpu_.stepping())));
		r.push_back(row("Max CPUID leaf", fmt("0x%X", cpu_.maxLeaf())));
		DWORD nominal = nominalMHz();
		r.push_back(row("Base clock (nominal)", fmt("%lu MHz", static_cast<unsigned long>(nominal))));

		std::vector<XProcessorPowerInfo> ppi(n);
		typedef LONG(WINAPI * CallNtPowerInfoFn)(int, PVOID, ULONG, PVOID, ULONG);
		static CallNtPowerInfoFn callNtPower = []() -> CallNtPowerInfoFn {
			HMODULE mod = LoadLibraryA("powrprof.dll");
			if (!mod) return NULL;
			return reinterpret_cast<CallNtPowerInfoFn>(
				reinterpret_cast<void *>(GetProcAddress(mod, "CallNtPowerInformation")));
		}();
		bool haveClocks = callNtPower && callNtPower(kProcessorInformationLevel, NULL, 0, &ppi[0],
				static_cast<ULONG>(ppi.size() * sizeof(ppi[0]))) == 0;
		double maxMhz = 1;
		if (haveClocks) {
			maxMhz = ppi[0].MaxMhz ? ppi[0].MaxMhz : (nominal ? nominal : 1);
			r.push_back(section("CLOCKS"));
			r.push_back(row("Max clock", fmt("%lu MHz", static_cast<unsigned long>(ppi[0].MaxMhz))));
			r.push_back(row("Current clock (thread 0)", fmt("%lu MHz", static_cast<unsigned long>(ppi[0].CurrentMhz))));
			r.push_back(row("Clock limit", fmt("%lu MHz", static_cast<unsigned long>(ppi[0].MhzLimit))));
		}

		r.push_back(section("CACHES"));
		{
			Pairs cp = topo_.caches();
			for (size_t i = 0; i < cp.size(); i++) r.push_back(row(cp[i].first, cp[i].second));
		}

		r.push_back(section("PER-THREAD LOAD" + std::string(haveClocks ? " & CLOCK" : "")));
		const std::vector<double> &cl = load_.cores();
		for (int i = 0; i < n; i++) {
			double ld = i < static_cast<int>(cl.size()) ? cl[i] : 0.0;
			std::string v = fmt("%.0f%%", ld);
			if (haveClocks) v += fmt("   |   %lu MHz", static_cast<unsigned long>(ppi[i].CurrentMhz));
			r.push_back(bar(fmt("Thread %d", i), v, ld / 100.0, loadColor(ld)));
		}
		(void)maxMhz;
		return r;
	}

	/* ---------------- Caches ---------------- */
	Items caches() {
		Items r;
		r.push_back(section("CACHE HIERARCHY"));
		Pairs p = topo_.caches();
		for (size_t i = 0; i < p.size(); i++) r.push_back(row(p[i].first, p[i].second));
		return r;
	}

	/* ---------------- Features ---------------- */
	Items features() {
		Items r;
		std::vector<std::string> yes, no;
		for (size_t i = 0; i < sizeof(kFeatures) / sizeof(kFeatures[0]); i++) {
			if (cpu_.has(kFeatures[i].reg, kFeatures[i].bit)) yes.push_back(kFeatures[i].name);
			else no.push_back(kFeatures[i].name);
		}
		r.push_back(section(fmt("SUPPORTED  (%d)", static_cast<int>(yes.size()))));
		r.push_back(chips(yes, true));
		r.push_back(section(fmt("NOT AVAILABLE  (%d)", static_cast<int>(no.size()))));
		r.push_back(chips(no, false));
		return r;
	}

	/* ---------------- Memory ---------------- */
	Items memory() {
		Items r;
		const double gb = 1024.0 * 1024.0 * 1024.0;
		MEMORYSTATUSEX ms;
		memset(&ms, 0, sizeof(ms));
		ms.dwLength = sizeof(ms);
		r.push_back(section("PHYSICAL MEMORY"));
		if (GlobalMemoryStatusEx(&ms)) {
			double used = (ms.ullTotalPhys - ms.ullAvailPhys) / gb;
			r.push_back(bar("Memory usage", fmt("%.2f / %.2f GB", used, ms.ullTotalPhys / gb),
				ms.dwMemoryLoad / 100.0, loadColor(ms.dwMemoryLoad)));
			r.push_back(row("Total RAM", fmt("%.2f GB", ms.ullTotalPhys / gb)));
			r.push_back(row("In use", fmt("%.2f GB  (%lu%%)", used, static_cast<unsigned long>(ms.dwMemoryLoad))));
			r.push_back(row("Available", fmt("%.2f GB", ms.ullAvailPhys / gb)));

			r.push_back(section("VIRTUAL MEMORY"));
			double commitUsed = static_cast<double>(ms.ullTotalPageFile - ms.ullAvailPageFile);
			double commitPct = ms.ullTotalPageFile ? 100.0 * commitUsed / static_cast<double>(ms.ullTotalPageFile) : 0.0;
			r.push_back(bar("Commit charge", fmt("%.2f / %.2f GB", commitUsed / gb, ms.ullTotalPageFile / gb),
				commitPct / 100.0, loadColor(commitPct)));
			r.push_back(row("Commit limit (RAM + page file)", fmt("%.2f GB", ms.ullTotalPageFile / gb)));
			r.push_back(row("Commit available", fmt("%.2f GB", ms.ullAvailPageFile / gb)));
			r.push_back(row("Process address space", fmt("%s", humanBytes(static_cast<double>(ms.ullTotalVirtual)).c_str())));
			r.push_back(row("Process address space free", fmt("%s", humanBytes(static_cast<double>(ms.ullAvailVirtual)).c_str())));
		}

		XPerfInfo pi;
		memset(&pi, 0, sizeof(pi));
		pi.cb = sizeof(pi);
		typedef BOOL(WINAPI * PerfFn)(XPerfInfo *, DWORD);
		HMODULE ps = LoadLibraryA("psapi.dll");
		PerfFn pf = ps ? reinterpret_cast<PerfFn>(reinterpret_cast<void *>(GetProcAddress(ps, "GetPerformanceInfo"))) : NULL;
		if (pf && pf(&pi, sizeof(pi))) {
			double ps2 = static_cast<double>(pi.pageSize);
			r.push_back(section("SYSTEM RESOURCES"));
			r.push_back(row("Processes", fmt("%lu", static_cast<unsigned long>(pi.processCount))));
			r.push_back(row("Threads", fmt("%lu", static_cast<unsigned long>(pi.threadCount))));
			r.push_back(row("Handles", fmt("%lu", static_cast<unsigned long>(pi.handleCount))));
			r.push_back(row("System cache", humanBytes(pi.sysCache * ps2)));
			r.push_back(row("Kernel memory (total)", humanBytes(pi.kernelTotal * ps2)));
			r.push_back(row("Kernel paged pool", humanBytes(pi.kernelPaged * ps2)));
			r.push_back(row("Kernel non-paged pool", humanBytes(pi.kernelNonpaged * ps2)));
			r.push_back(row("Commit peak", humanBytes(pi.commitPeak * ps2)));
		}

		const MemInfo &mi = memInfo();
		if (!mi.modules.empty()) {
			ULONGLONG total = 0;
			for (size_t i = 0; i < mi.modules.size(); i++) total += mi.modules[i].sizeMB;
			r.push_back(section("INSTALLED MODULES"));
			if (mi.totalSlots > 0)
				r.push_back(row("Slots populated", fmt("%d of %d", static_cast<int>(mi.modules.size()), mi.totalSlots)));
			else
				r.push_back(row("Modules", fmt("%d", static_cast<int>(mi.modules.size()))));
			r.push_back(row("Installed capacity", fmt("%.0f GB", total / 1024.0)));
			for (size_t i = 0; i < mi.modules.size(); i++) {
				const MemModule &m = mi.modules[i];
				std::string title = fmt("MODULE %d", static_cast<int>(i + 1));
				if (meaningful(m.locator)) title += "  -  " + m.locator;
				r.push_back(section(title));
				r.push_back(row("Capacity", fmt("%.0f GB", m.sizeMB / 1024.0)));
				r.push_back(row("Type", m.type + "  (" + m.form + ")"));
				if (m.speed) r.push_back(row("Rated speed", fmt("%u MT/s", m.speed)));
				if (m.confSpeed) r.push_back(row("Configured speed", fmt("%u MT/s", m.confSpeed)));
				rowIf(r, "Bank", m.bank);
				rowIf(r, "Manufacturer", m.manuf);
				rowIf(r, "Part number", m.part);
				rowIf(r, "Serial number", m.serial);
			}
		}
		return r;
	}

	/* ---------------- Graphics ---------------- */
	Items graphics() {
		Items r;
		const char *base = "SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}\\";
		int gpuCount = 0;
		for (int i = 0; i < 32; i++) {
			std::string path = std::string(base) + fmt("%04d", i);
			std::string desc = regStr(HKEY_LOCAL_MACHINE, path.c_str(), "DriverDesc");
			if (desc.empty()) continue;
			gpuCount++;
			r.push_back(section("GPU " + fmt("%d", gpuCount) + "  -  " + desc));
			ULONGLONG vram = 0;
			if (!regU64(HKEY_LOCAL_MACHINE, path.c_str(), "HardwareInformation.qwMemorySize", vram))
				regU64(HKEY_LOCAL_MACHINE, path.c_str(), "HardwareInformation.MemorySize", vram);
			if (vram) r.push_back(row("Video memory", humanBytes(static_cast<double>(vram))));
			rowIf(r, "Chip type", regStr(HKEY_LOCAL_MACHINE, path.c_str(), "HardwareInformation.ChipType"));
			rowIf(r, "DAC type", regStr(HKEY_LOCAL_MACHINE, path.c_str(), "HardwareInformation.DacType"));
			rowIf(r, "Driver version", regStr(HKEY_LOCAL_MACHINE, path.c_str(), "DriverVersion"));
			rowIf(r, "Driver date", regStr(HKEY_LOCAL_MACHINE, path.c_str(), "DriverDate"));
			rowIf(r, "Driver provider", regStr(HKEY_LOCAL_MACHINE, path.c_str(), "ProviderName"));
		}
		if (gpuCount == 0) {
			r.push_back(section("GPU"));
			r.push_back(row("Adapter", "No information available"));
		}

		HDC sdc = GetDC(NULL);
		int dpi = sdc ? GetDeviceCaps(sdc, LOGPIXELSX) : 96;
		if (sdc) ReleaseDC(NULL, sdc);

		int shown = 0;
		DISPLAY_DEVICEA dd;
		for (int i = 0;; i++) {
			memset(&dd, 0, sizeof(dd));
			dd.cb = sizeof(dd);
			if (!EnumDisplayDevicesA(NULL, i, &dd, 0)) break;
			if (!(dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP)) continue;
			shown++;
			DEVMODEA dm;
			memset(&dm, 0, sizeof(dm));
			dm.dmSize = sizeof(dm);
			bool ok = EnumDisplaySettingsA(dd.DeviceName, ENUM_CURRENT_SETTINGS, &dm) != 0;

			std::string monitor;
			DISPLAY_DEVICEA mon;
			for (int j = 0;; j++) {
				memset(&mon, 0, sizeof(mon));
				mon.cb = sizeof(mon);
				if (!EnumDisplayDevicesA(dd.DeviceName, j, &mon, 0)) break;
				if (mon.StateFlags & DISPLAY_DEVICE_ACTIVE) { monitor = mon.DeviceString; break; }
			}

			r.push_back(section(fmt("DISPLAY %d%s", shown, (dd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) ? "  (primary)" : "")));
			rowIf(r, "Monitor", monitor);
			rowIf(r, "Connected to", dd.DeviceString);
			r.push_back(row("Device name", dd.DeviceName));
			if (ok) {
				r.push_back(row("Resolution", fmt("%lu x %lu", static_cast<unsigned long>(dm.dmPelsWidth),
					static_cast<unsigned long>(dm.dmPelsHeight))));
				r.push_back(row("Refresh rate", fmt("%lu Hz", static_cast<unsigned long>(dm.dmDisplayFrequency))));
				r.push_back(row("Color depth", fmt("%lu-bit", static_cast<unsigned long>(dm.dmBitsPerPel))));
				r.push_back(row("Position", fmt("%ld, %ld", static_cast<long>(dm.dmPosition.x), static_cast<long>(dm.dmPosition.y))));
			}
		}
		r.push_back(section("DESKTOP"));
		r.push_back(row("Monitors (active)", fmt("%d", GetSystemMetrics(SM_CMONITORS))));
		r.push_back(row("Virtual desktop", fmt("%d x %d", GetSystemMetrics(SM_CXVIRTUALSCREEN), GetSystemMetrics(SM_CYVIRTUALSCREEN))));
		r.push_back(row("System DPI", fmt("%d  (%d%% scaling)", dpi, dpi * 100 / 96)));
		return r;
	}

	/* ---------------- Storage ---------------- */
	static std::string descStr(const BYTE *buf, DWORD off, DWORD total) {
		if (off == 0 || off >= total) return "";
		return trim(reinterpret_cast<const char *>(buf + off));
	}

	static const char *busName(int t) {
		switch (t) {
			case 1: return "SCSI";
			case 2: return "ATAPI";
			case 3: return "ATA";
			case 4: return "IEEE 1394";
			case 6: return "Fibre Channel";
			case 7: return "USB";
			case 8: return "RAID";
			case 9: return "iSCSI";
			case 10: return "SAS";
			case 11: return "SATA";
			case 12: return "SD";
			case 13: return "MMC";
			case 14: return "Virtual";
			case 15: return "File-backed virtual";
			case 16: return "Storage Spaces";
			case 17: return "NVMe";
		}
		return "Unknown";
	}

	Items storage() {
		Items r;
		int found = 0;
		for (int i = 0; i < 16; i++) {
			char path[64];
			snprintf(path, sizeof(path), "\\\\.\\PhysicalDrive%d", i);
			HANDLE h = CreateFileA(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
			if (h == INVALID_HANDLE_VALUE) continue;

			BYTE buf[1024];
			memset(buf, 0, sizeof(buf));
			STORAGE_PROPERTY_QUERY q;
			memset(&q, 0, sizeof(q));
			q.PropertyId = StorageDeviceProperty;
			q.QueryType = PropertyStandardQuery;
			DWORD ret = 0;
			std::string model, rev, serial;
			int bus = 0;
			if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), buf, sizeof(buf) - 1, &ret, NULL)) {
				const STORAGE_DEVICE_DESCRIPTOR *d = reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR *>(buf);
				std::string vendor = descStr(buf, d->VendorIdOffset, ret);
				std::string prod = descStr(buf, d->ProductIdOffset, ret);
				model = trim(vendor + (vendor.empty() ? "" : " ") + prod);
				rev = descStr(buf, d->ProductRevisionOffset, ret);
				serial = descStr(buf, d->SerialNumberOffset, ret);
				bus = static_cast<int>(d->BusType);
			}

			std::string kind = "Unknown";
			{
				STORAGE_PROPERTY_QUERY q2;
				memset(&q2, 0, sizeof(q2));
				q2.PropertyId = static_cast<STORAGE_PROPERTY_ID>(7); /* StorageDeviceSeekPenaltyProperty */
				q2.QueryType = PropertyStandardQuery;
				XSeekPenalty sp;
				memset(&sp, 0, sizeof(sp));
				DWORD r2 = 0;
				if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q2, sizeof(q2), &sp, sizeof(sp), &r2, NULL))
					kind = sp.IncursSeekPenalty ? "HDD (rotational)" : "SSD / flash";
				else if (bus == 17)
					kind = "SSD (NVMe)";
			}

			union { DISK_GEOMETRY_EX g; BYTE raw[512]; } u;
			memset(&u, 0, sizeof(u));
			ULONGLONG size = 0;
			DWORD r3 = 0;
			if (DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, NULL, 0, &u, sizeof(u), &r3, NULL))
				size = static_cast<ULONGLONG>(u.g.DiskSize.QuadPart);
			CloseHandle(h);

			found++;
			r.push_back(section(fmt("DISK %d  -  ", i) + (model.empty() ? std::string("Unknown device") : model)));
			if (size) r.push_back(row("Capacity", humanBytes(static_cast<double>(size))));
			r.push_back(row("Media type", kind));
			r.push_back(row("Interface", busName(bus)));
			rowIf(r, "Firmware", rev);
			rowIf(r, "Serial number", serial);
		}
		if (!found) {
			r.push_back(section("PHYSICAL DISKS"));
			r.push_back(row("Disks", "No information available"));
		}

		r.push_back(section("VOLUMES"));
		DWORD mask = GetLogicalDrives();
		for (int d = 0; d < 26; d++) {
			if (!(mask & (1u << d))) continue;
			char root[4] = {static_cast<char>('A' + d), ':', '\\', 0};
			UINT t = GetDriveTypeA(root);
			const char *tn = "Unknown";
			switch (t) {
				case DRIVE_REMOVABLE: tn = "Removable"; break;
				case DRIVE_FIXED:     tn = "Local disk"; break;
				case DRIVE_REMOTE:    tn = "Network"; break;
				case DRIVE_CDROM:     tn = "Optical"; break;
				case DRIVE_RAMDISK:   tn = "RAM disk"; break;
			}
			char label[MAX_PATH + 1] = {}, fs[MAX_PATH + 1] = {};
			DWORD serial = 0, maxc = 0, flags = 0;
			GetVolumeInformationA(root, label, MAX_PATH, &serial, &maxc, &flags, fs, MAX_PATH);
			ULARGE_INTEGER avail, total, freeb;
			std::string name = fmt("%c:  %s", root[0], label[0] ? label : tn);
			if (GetDiskFreeSpaceExA(root, &avail, &total, &freeb) && total.QuadPart) {
				double used = static_cast<double>(total.QuadPart - freeb.QuadPart);
				double pct = 100.0 * used / static_cast<double>(total.QuadPart);
				r.push_back(bar(name,
					fmt("%s free of %s   |   %s   |   %s", humanBytes(static_cast<double>(freeb.QuadPart)).c_str(),
						humanBytes(static_cast<double>(total.QuadPart)).c_str(), fs[0] ? fs : "?", tn),
					pct / 100.0, loadColor(pct)));
			} else {
				r.push_back(row(name, fmt("%s   |   not ready / no media", tn), col::dim));
			}
		}
		return r;
	}

	/* ---------------- Network ---------------- */
	Items network() {
		Items r;
		r.push_back(section("HOST"));
		ULONG fl = 0;
		GetNetworkParams(NULL, &fl);
		if (fl) {
			std::vector<BYTE> fb(fl);
			FIXED_INFO *fi = reinterpret_cast<FIXED_INFO *>(&fb[0]);
			if (GetNetworkParams(fi, &fl) == NO_ERROR) {
				rowIf(r, "Host name", fi->HostName);
				rowIf(r, "Domain", fi->DomainName);
				std::string dns;
				for (IP_ADDR_STRING *a = &fi->DnsServerList; a; a = a->Next) {
					if (!a->IpAddress.String[0]) continue;
					if (!dns.empty()) dns += ",  ";
					dns += a->IpAddress.String;
				}
				rowIf(r, "DNS servers", dns);
			}
		}

		ULONG len = 0;
		GetAdaptersInfo(NULL, &len);
		int count = 0;
		if (len) {
			std::vector<BYTE> buf(len);
			IP_ADAPTER_INFO *a = reinterpret_cast<IP_ADAPTER_INFO *>(&buf[0]);
			if (GetAdaptersInfo(a, &len) == NO_ERROR) {
				for (; a; a = a->Next) {
					count++;
					r.push_back(section("ADAPTER  -  " + trim(a->Description)));
					const char *tn = "Other";
					switch (a->Type) {
						case 6:  tn = "Ethernet"; break;
						case 71: tn = "Wi-Fi (802.11)"; break;
						case 23: tn = "PPP"; break;
						case 24: tn = "Loopback"; break;
						case 131: tn = "Tunnel"; break;
					}
					r.push_back(row("Type", tn));

					MIB_IFROW ifr;
					memset(&ifr, 0, sizeof(ifr));
					ifr.dwIndex = a->Index;
					if (GetIfEntry(&ifr) == NO_ERROR) {
						bool up = ifr.dwOperStatus == 4 || ifr.dwOperStatus == 5;
						r.push_back(row("Status", up ? "Connected" : "Disconnected", up ? col::green : col::red));
						if (ifr.dwSpeed)
							r.push_back(row("Link speed", ifr.dwSpeed >= 1000000
								? fmt("%lu Mbps", static_cast<unsigned long>(ifr.dwSpeed / 1000000))
								: fmt("%lu Kbps", static_cast<unsigned long>(ifr.dwSpeed / 1000))));
						r.push_back(row("MTU", fmt("%lu", static_cast<unsigned long>(ifr.dwMtu))));
						r.push_back(row("Received", humanBytes(static_cast<double>(ifr.dwInOctets))));
						r.push_back(row("Sent", humanBytes(static_cast<double>(ifr.dwOutOctets))));
					}

					std::string mac;
					for (UINT i = 0; i < a->AddressLength; i++)
						mac += fmt(i ? "-%02X" : "%02X", a->Address[i]);
					rowIf(r, "MAC address", mac);

					std::string ips, masks;
					for (IP_ADDR_STRING *p = &a->IpAddressList; p; p = p->Next) {
						if (!p->IpAddress.String[0]) continue;
						if (!ips.empty()) { ips += ",  "; masks += ",  "; }
						ips += p->IpAddress.String;
						masks += p->IpMask.String;
					}
					if (ips != "0.0.0.0") {
						rowIf(r, "IPv4 address", ips);
						rowIf(r, "Subnet mask", masks);
					}
					std::string gw = a->GatewayList.IpAddress.String;
					if (gw != "0.0.0.0") rowIf(r, "Gateway", gw);
					r.push_back(row("DHCP", a->DhcpEnabled ? "Enabled" : "Disabled"));
					if (a->DhcpEnabled && std::string(a->DhcpServer.IpAddress.String) != "255.255.255.255")
						rowIf(r, "DHCP server", a->DhcpServer.IpAddress.String);
				}
			}
		}
		if (!count) {
			r.push_back(section("ADAPTERS"));
			r.push_back(row("Network adapters", "None found"));
		}
		return r;
	}

	/* ---------------- Mainboard ---------------- */
	Items mainboard() {
		Items r;
		const BoardInfo &b = boardInfo();
		const char *bios = "HARDWARE\\DESCRIPTION\\System\\BIOS";
		auto pick = [&](const std::string &smb, const char *regName) -> std::string {
			return meaningful(smb) ? smb : regStr(HKEY_LOCAL_MACHINE, bios, regName);
		};
		r.push_back(section("SYSTEM"));
		rowIf(r, "Manufacturer", pick(b.sysManuf, "SystemManufacturer"));
		rowIf(r, "Model", pick(b.sysProduct, "SystemProductName"));
		rowIf(r, "Version", pick(b.sysVersion, "SystemVersion"));
		rowIf(r, "Family", regStr(HKEY_LOCAL_MACHINE, bios, "SystemFamily"));
		rowIf(r, "SKU", regStr(HKEY_LOCAL_MACHINE, bios, "SystemSKU"));
		rowIf(r, "Serial number", b.sysSerial);
		rowIf(r, "UUID", b.sysUuid);
		rowIf(r, "Chassis", b.chassis);

		r.push_back(section("MOTHERBOARD"));
		rowIf(r, "Manufacturer", pick(b.boardManuf, "BaseBoardManufacturer"));
		rowIf(r, "Model", pick(b.boardProduct, "BaseBoardProduct"));
		rowIf(r, "Version", pick(b.boardVersion, "BaseBoardVersion"));
		rowIf(r, "Serial number", b.boardSerial);

		r.push_back(section("BIOS / UEFI"));
		rowIf(r, "Vendor", pick(b.biosVendor, "BIOSVendor"));
		rowIf(r, "Version", pick(b.biosVersion, "BIOSVersion"));
		rowIf(r, "Release date", pick(b.biosDate, "BIOSReleaseDate"));
		if (b.romKB) r.push_back(row("ROM size", fmt("%llu KB", b.romKB)));
		if (!b.smbios.empty()) r.push_back(row("SMBIOS version", b.smbios));
		{
			typedef BOOL(WINAPI * FwTypeFn)(DWORD *);
			HMODULE k = GetModuleHandleA("kernel32.dll");
			FwTypeFn ft = k ? reinterpret_cast<FwTypeFn>(reinterpret_cast<void *>(GetProcAddress(k, "GetFirmwareType"))) : NULL;
			DWORD t = 0;
			if (ft && ft(&t)) r.push_back(row("Firmware mode", t == 1 ? "Legacy BIOS" : (t == 2 ? "UEFI" : "Unknown")));
		}
		return r;
	}

	/* ---------------- System ---------------- */
	Items system() {
		Items r;

		/* --- operating system --- */
		r.push_back(section("OPERATING SYSTEM"));
		const char *cv = "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
		OSVERSIONINFOW vi;
		memset(&vi, 0, sizeof(vi));
		vi.dwOSVersionInfoSize = sizeof(vi);
		typedef LONG(WINAPI * RtlGetVersionFn)(OSVERSIONINFOW *);
		HMODULE nt = GetModuleHandleA("ntdll.dll");
		RtlGetVersionFn rgv = nt ? reinterpret_cast<RtlGetVersionFn>(
			reinterpret_cast<void *>(GetProcAddress(nt, "RtlGetVersion"))) : NULL;
		bool haveVer = rgv && rgv(&vi) == 0;

		std::string prod = regStr(HKEY_LOCAL_MACHINE, cv, "ProductName");
		if (haveVer && vi.dwBuildNumber >= 22000) {
			size_t p = prod.find("Windows 10");
			if (p != std::string::npos) prod.replace(p, 10, "Windows 11");
		}
		rowIf(r, "Name", prod);
		rowIf(r, "Edition", regStr(HKEY_LOCAL_MACHINE, cv, "EditionID"));
		std::string dv = regStr(HKEY_LOCAL_MACHINE, cv, "DisplayVersion");
		if (dv.empty()) dv = regStr(HKEY_LOCAL_MACHINE, cv, "ReleaseId");
		rowIf(r, "Version", dv);
		if (haveVer) {
			ULONGLONG ubr = 0;
			regU64(HKEY_LOCAL_MACHINE, cv, "UBR", ubr);
			r.push_back(row("Build", fmt("%lu.%lu.%lu%s", static_cast<unsigned long>(vi.dwMajorVersion),
				static_cast<unsigned long>(vi.dwMinorVersion), static_cast<unsigned long>(vi.dwBuildNumber),
				ubr ? fmt(".%lu", static_cast<unsigned long>(ubr)).c_str() : "")));
		}
		SYSTEM_INFO si;
		GetNativeSystemInfo(&si);
		const char *arch = "Unknown";
		switch (si.wProcessorArchitecture) {
			case PROCESSOR_ARCHITECTURE_AMD64: arch = "x64 (AMD64)"; break;
			case PROCESSOR_ARCHITECTURE_INTEL: arch = "x86"; break;
			case PROCESSOR_ARCHITECTURE_ARM64: arch = "ARM64"; break;
			case PROCESSOR_ARCHITECTURE_ARM:   arch = "ARM"; break;
		}
		r.push_back(row("Architecture", arch));
		ULONGLONG inst = 0;
		if (regU64(HKEY_LOCAL_MACHINE, cv, "InstallDate", inst) && inst) {
			time_t t = static_cast<time_t>(inst);
			struct tm *tmv = localtime(&t);
			char tb[64];
			if (tmv && strftime(tb, sizeof(tb), "%Y-%m-%d  %H:%M", tmv)) r.push_back(row("Installed on", tb));
		}
		r.push_back(row("Page size", fmt("%lu B", static_cast<unsigned long>(si.dwPageSize))));
		r.push_back(row("Allocation granularity", fmt("%lu KB", static_cast<unsigned long>(si.dwAllocationGranularity / 1024))));
		r.push_back(row("Boot mode", GetSystemMetrics(SM_CLEANBOOT) == 0 ? "Normal" :
			(GetSystemMetrics(SM_CLEANBOOT) == 1 ? "Safe mode" : "Safe mode with networking")));

		/* --- session --- */
		r.push_back(section("SESSION"));
		char name[MAX_COMPUTERNAME_LENGTH + 1];
		DWORD sz = sizeof(name);
		if (GetComputerNameA(name, &sz)) r.push_back(row("Computer name", name));
		char user[256];
		DWORD usz = sizeof(user);
		if (GetUserNameA(user, &usz)) r.push_back(row("User name", user));
		ULONGLONG s = GetTickCount64() / 1000ull;
		r.push_back(row("Uptime", fmt("%llu d  %llu h  %llu m", s / 86400ull, (s / 3600ull) % 24ull, (s / 60ull) % 60ull)));
		TIME_ZONE_INFORMATION tz;
		DWORD tzr = GetTimeZoneInformation(&tz);
		bool dst = tzr == TIME_ZONE_ID_DAYLIGHT;
		int mins = -(static_cast<int>(tz.Bias) + (dst ? static_cast<int>(tz.DaylightBias) : static_cast<int>(tz.StandardBias)));
		r.push_back(row("Time zone", fmt("%s  (UTC%c%d:%02d)", fromWide(dst ? tz.DaylightName : tz.StandardName).c_str(),
			mins < 0 ? '-' : '+', std::abs(mins) / 60, std::abs(mins) % 60)));

		/* --- power --- */
		SYSTEM_POWER_STATUS sps;
		if (GetSystemPowerStatus(&sps)) {
			r.push_back(section("POWER"));
			r.push_back(row("Power source", sps.ACLineStatus == 1 ? "AC (plugged in)" :
				(sps.ACLineStatus == 0 ? "Battery" : "Unknown")));
			if (sps.BatteryFlag == 128) {
				r.push_back(row("Battery", "Not present"));
			} else {
				if (sps.BatteryLifePercent != 255)
					r.push_back(bar("Battery level", fmt("%d%%%s", sps.BatteryLifePercent,
						(sps.BatteryFlag & 8) ? "  (charging)" : ""),
						sps.BatteryLifePercent / 100.0,
						sps.BatteryLifePercent < 20 ? col::red : (sps.BatteryLifePercent < 50 ? col::amber : col::green)));
				if (sps.BatteryLifeTime != 0xFFFFFFFFu)
					r.push_back(row("Time remaining", fmt("%lu h  %lu m",
						static_cast<unsigned long>(sps.BatteryLifeTime / 3600),
						static_cast<unsigned long>((sps.BatteryLifeTime / 60) % 60))));
			}
		}
		return r;
	}

private:
	CpuId cpu_;
	Topology topo_;
	CpuLoad load_;
	double lastLoad_;
};

/* ------------------------------------------------------------------ */
/* GDI painter                                                         */
/* ------------------------------------------------------------------ */

class Painter {
public:
	explicit Painter(HDC dc) : dc_(dc) { SetBkMode(dc_, TRANSPARENT); }

	void rect(int x, int y, int w, int h, COLORREF c) {
		RECT r = {x, y, x + w, y + h};
		HBRUSH b = CreateSolidBrush(c);
		FillRect(dc_, &r, b);
		DeleteObject(b);
	}

	void round(int x, int y, int w, int h, int rad, COLORREF c) {
		HBRUSH b = CreateSolidBrush(c);
		HGDIOBJ ob = SelectObject(dc_, b);
		HGDIOBJ op = SelectObject(dc_, GetStockObject(NULL_PEN));
		RoundRect(dc_, x, y, x + w + 1, y + h + 1, rad * 2, rad * 2);
		SelectObject(dc_, op);
		SelectObject(dc_, ob);
		DeleteObject(b);
	}

	void text(const std::string &s, HFONT f, COLORREF c, int x, int y, int w, int h, UINT flags) {
		RECT r = {x, y, x + w, y + h};
		HGDIOBJ of = SelectObject(dc_, f);
		SetTextColor(dc_, c);
		DrawTextA(dc_, s.c_str(), static_cast<int>(s.size()), &r,
			flags | DT_NOPREFIX | DT_SINGLELINE);
		SelectObject(dc_, of);
	}

private:
	HDC dc_;
};

/* ------------------------------------------------------------------ */
/* Main window                                                         */
/* ------------------------------------------------------------------ */

const int kTabCount = 11;
const char *const kTabNames[kTabCount] = {"CPU", "Features", "Mainboard", "Memory", "Graphics", "Storage",
	"Network", "System", "Bench", "Overlay", "About"};
enum Tab { T_CPU, T_FEATURES, T_BOARD, T_MEMORY, T_GRAPHICS, T_STORAGE, T_NETWORK, T_SYSTEM, T_BENCH, T_OVERLAY, T_ABOUT };

/* widget actions */
enum Action {
	A_NONE, A_GLOBAL, A_APP, A_DEFPOLICY, A_APPS, A_METRIC, A_THEME, A_ACCENT, A_OPACITY, A_SCALE, A_BG,
	A_FONT, A_INTERVAL, A_BARS, A_STATUS, A_LOCK, A_SNAP, A_RESET, A_ADMIN, A_TRAY, A_BENCH, A_REPORT
};

/* control-menu commands (overlay right-click / tray) */
enum MenuCmd {
	MC_GLOBAL = 100, MC_APP, MC_LOCK, MC_SNAP0, MC_SNAP1, MC_SNAP2, MC_SNAP3, MC_OPEN, MC_ADMIN, MC_EXIT
};

const UINT WM_VK_TRAY = WM_APP + 1;
const UINT WM_VK_SHOW = WM_APP + 2;

std::string itemsToText(const Items &items) {
	std::string o;
	for (size_t i = 0; i < items.size(); i++) {
		const Item &it = items[i];
		switch (it.kind) {
			case KHero:    o += it.a + "   (" + it.b + ")\r\n"; break;
			case KSection: o += "\r\n[" + it.a + "]\r\n"; break;
			case KRow:     o += fmt("  %-34s %s\r\n", it.a.c_str(), it.b.c_str()); break;
			case KBar:     o += fmt("  %-34s %s\r\n", it.a.c_str(), it.b.c_str()); break;
			case KChips: {
				o += "  ";
				for (size_t k = 0; k < it.chips.size(); k++) o += (k ? ", " : "") + it.chips[k];
				o += "\r\n";
				break;
			}
			default: break;
		}
	}
	return o;
}

class MainWindow {
public:
	MainWindow()
		: hwnd_(NULL), hInst_(NULL), dpi_(96), tab_(T_CPU), hover_(-1), scroll_(0), total_(0), tracking_(false),
		  fTitle_(NULL), fHero_(NULL), fBody_(NULL), fSmall_(NULL), fSection_(NULL), fBig_(NULL),
		  iconBig_(NULL), iconSmall_(NULL), iconOverlay_(NULL), dragging_(false), hoverId_(0), hoverIdx_(-1),
		  appsTick_(0), taskbarMsg_(0), exiting_(false), curTop_(0), curBottom_(0) {
		hotkeyOk_[0] = hotkeyOk_[1] = hotkeyOk_[2] = hotkeyOk_[3] = false;
	}

	bool create(HINSTANCE hInst) {
		hInst_ = hInst;
		HDC sdc = GetDC(NULL);
		dpi_ = GetDeviceCaps(sdc, LOGPIXELSY);
		ReleaseDC(NULL, sdc);
		if (dpi_ <= 0) dpi_ = 96;

		iconBig_ = static_cast<HICON>(LoadImageA(hInst, MAKEINTRESOURCEA(IDI_APPICON), IMAGE_ICON,
			GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
		iconSmall_ = static_cast<HICON>(LoadImageA(hInst, MAKEINTRESOURCEA(IDI_APPICON), IMAGE_ICON,
			GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
		iconOverlay_ = static_cast<HICON>(LoadImageA(hInst, MAKEINTRESOURCEA(IDI_APPICON), IMAGE_ICON, 48, 48, LR_DEFAULTCOLOR));
		if (!iconBig_) iconBig_ = LoadIconA(NULL, IDI_APPLICATION);
		if (!iconSmall_) iconSmall_ = iconBig_;
		if (!iconOverlay_) iconOverlay_ = iconBig_;

		WNDCLASSEXA wc;
		memset(&wc, 0, sizeof(wc));
		wc.cbSize = sizeof(wc);
		wc.lpfnWndProc = &MainWindow::proc;
		wc.hInstance = hInst;
		wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
		wc.hbrBackground = NULL;
		wc.lpszClassName = "VKXPUWindowClass";
		wc.hIcon = iconBig_;
		wc.hIconSm = iconSmall_;
		if (!RegisterClassExA(&wc)) {
			MessageBoxA(NULL, "Window Registration Failed!", "VK-XPU", MB_ICONEXCLAMATION | MB_OK);
			return false;
		}
		hwnd_ = CreateWindowExA(0, "VKXPUWindowClass", "VK-XPU",
			WS_VISIBLE | WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
			S(1040), S(760), NULL, NULL, hInst, this);
		if (!hwnd_) {
			MessageBoxA(NULL, "Window Creation Failed!", "VK-XPU", MB_ICONEXCLAMATION | MB_OK);
			return false;
		}
		return true;
	}

private:
	int S(int v) const { return MulDiv(v, dpi_, 96); }
	int margin() const { return S(22); }
	int headerBottom() const { return S(130); }
	int footerH() const { return S(30); }

	/* ---------------------------------------------------------------- */
	/* settings persistence                                              */
	/* ---------------------------------------------------------------- */

	static std::string settingsDir() {
		const char *a = getenv("APPDATA");
		return std::string(a && *a ? a : ".") + "\\VK-XPU";
	}
	static std::string settingsFile() { return settingsDir() + "\\settings.ini"; }

	void loadSettings() {
		FILE *f = fopen(settingsFile().c_str(), "rb");
		if (!f) return;
		std::string text;
		char buf[4096];
		size_t n;
		while ((n = fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, n);
		fclose(f);
		vk::parse(text, cfg_);
	}

	void saveSettings() {
		CreateDirectoryA(settingsDir().c_str(), NULL);
		FILE *f = fopen(settingsFile().c_str(), "wb");
		if (!f) return;
		std::string t = vk::serialize(cfg_);
		fwrite(t.data(), 1, t.size(), f);
		fclose(f);
	}

	/* every settings change goes through here */
	void changed(bool save = true) {
		ov_.applySettings();
		if (save) saveSettings();
		updateTray();
		if (tab_ == T_OVERLAY) rebuild();
		InvalidateRect(hwnd_, NULL, FALSE);
	}

	/* ---------------------------------------------------------------- */
	/* tray icon, hotkeys, control menu                                  */
	/* ---------------------------------------------------------------- */

	void addTray() {
		NOTIFYICONDATAA nid;
		memset(&nid, 0, sizeof(nid));
		nid.cbSize = sizeof(nid);
		nid.hWnd = hwnd_;
		nid.uID = 1;
		nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
		nid.uCallbackMessage = WM_VK_TRAY;
		nid.hIcon = iconSmall_;
		std::string tip = trayTip();
		strncpy(nid.szTip, tip.c_str(), sizeof(nid.szTip) - 1);
		Shell_NotifyIconA(NIM_ADD, &nid);
	}

	void updateTray() {
		NOTIFYICONDATAA nid;
		memset(&nid, 0, sizeof(nid));
		nid.cbSize = sizeof(nid);
		nid.hWnd = hwnd_;
		nid.uID = 1;
		nid.uFlags = NIF_TIP;
		std::string tip = trayTip();
		strncpy(nid.szTip, tip.c_str(), sizeof(nid.szTip) - 1);
		Shell_NotifyIconA(NIM_MODIFY, &nid);
	}

	void removeTray() {
		NOTIFYICONDATAA nid;
		memset(&nid, 0, sizeof(nid));
		nid.cbSize = sizeof(nid);
		nid.hWnd = hwnd_;
		nid.uID = 1;
		Shell_NotifyIconA(NIM_DELETE, &nid);
	}

	std::string trayTip() const {
		return std::string("VK-XPU - overlay ") + (cfg_.globalOn ? "ON" : "OFF");
	}

	void registerHotkeys() {
		hotkeyOk_[0] = RegisterHotKey(hwnd_, 1, MOD_CONTROL | MOD_ALT | 0x4000, 'O') != 0;
		hotkeyOk_[1] = RegisterHotKey(hwnd_, 2, MOD_CONTROL | MOD_ALT | 0x4000, 'L') != 0;
		hotkeyOk_[2] = RegisterHotKey(hwnd_, 3, MOD_CONTROL | MOD_ALT | 0x4000, 'A') != 0;
		hotkeyOk_[3] = RegisterHotKey(hwnd_, 4, MOD_CONTROL | MOD_ALT | 0x4000, 'P') != 0;
	}

	void showMain() {
		ShowWindow(hwnd_, IsIconic(hwnd_) ? SW_RESTORE : SW_SHOW);
		SetForegroundWindow(hwnd_);
	}

	static std::string menuEscape(const std::string &s) {
		std::string o;
		for (size_t i = 0; i < s.size(); i++) { if (s[i] == '&') o += "&"; o += s[i]; }
		return o;
	}

	void toggleLastApp() {
		const std::string app = ov_.lastApp();
		if (app.empty()) return;
		vk::setAppRule(cfg_, app, !vk::appEnabled(cfg_, app));
		changed();
	}

	void showMenu(int x, int y) {
		HMENU m = CreatePopupMenu();
		HMENU snap = CreatePopupMenu();
		AppendMenuA(snap, MF_STRING | (cfg_.pin == 0 ? MF_CHECKED : 0), MC_SNAP0, "Top left");
		AppendMenuA(snap, MF_STRING | (cfg_.pin == 1 ? MF_CHECKED : 0), MC_SNAP1, "Top right");
		AppendMenuA(snap, MF_STRING | (cfg_.pin == 2 ? MF_CHECKED : 0), MC_SNAP2, "Bottom left");
		AppendMenuA(snap, MF_STRING | (cfg_.pin == 3 ? MF_CHECKED : 0), MC_SNAP3, "Bottom right");

		AppendMenuA(m, MF_STRING | (cfg_.globalOn ? MF_CHECKED : 0), MC_GLOBAL, "Overlay on (all applications)\tCtrl+Alt+O");
		const std::string app = ov_.lastApp();
		if (!app.empty())
			AppendMenuA(m, MF_STRING | (vk::appEnabled(cfg_, app) ? MF_CHECKED : 0), MC_APP,
				("Show on " + menuEscape(app) + "\tCtrl+Alt+A").c_str());
		else
			AppendMenuA(m, MF_STRING | MF_GRAYED, MC_APP, "Show on current application\tCtrl+Alt+A");
		AppendMenuA(m, MF_STRING | (cfg_.locked ? MF_CHECKED : 0), MC_LOCK, "Lock position (click-through)\tCtrl+Alt+L");
		AppendMenuA(m, MF_POPUP, reinterpret_cast<UINT_PTR>(snap), "Glue to corner");
		AppendMenuA(m, MF_SEPARATOR, 0, NULL);
		AppendMenuA(m, MF_STRING, MC_OPEN, "Open VK-XPU");
		if (!isElevated() && ov_.sensors().fps().state() != FpsMonitor::Unsupported)
			AppendMenuA(m, MF_STRING, MC_ADMIN, "Restart as administrator (enables FPS)");
		AppendMenuA(m, MF_STRING, MC_EXIT, "Exit");

		SetForegroundWindow(hwnd_);
		int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, x, y, 0, hwnd_, NULL);
		PostMessageA(hwnd_, WM_NULL, 0, 0);
		DestroyMenu(m); /* also destroys the submenu */

		switch (cmd) {
			case MC_GLOBAL: cfg_.globalOn = !cfg_.globalOn; changed(); break;
			case MC_APP:    toggleLastApp(); break;
			case MC_LOCK:   if (cfg_.pin >= 0) { cfg_.pin = -1; cfg_.locked = false; } else cfg_.locked = !cfg_.locked; changed(); break;
			case MC_SNAP0: case MC_SNAP1: case MC_SNAP2: case MC_SNAP3:
				ov_.snap(cmd - MC_SNAP0);
				break;
			case MC_OPEN:   showMain(); break;
			case MC_ADMIN:  restartAsAdmin(); break;
			case MC_EXIT:   exiting_ = true; DestroyWindow(hwnd_); break;
		}
	}

	void restartAsAdmin() {
		saveSettings();
		char exe[MAX_PATH * 2];
		DWORD n = GetModuleFileNameA(NULL, exe, sizeof(exe));
		if (!n) return;
		HINSTANCE r = ShellExecuteA(hwnd_, "runas", exe, NULL, NULL, SW_SHOWNORMAL);
		if (reinterpret_cast<INT_PTR>(r) > 32) { /* new elevated instance waits for our mutex, then takes over */
			exiting_ = true;
			DestroyWindow(hwnd_);
		}
	}

	/* ---------------------------------------------------------------- */
	/* reports                                                           */
	/* ---------------------------------------------------------------- */

	std::string buildReport() {
		char when[64] = {};
		time_t t = time(NULL);
		struct tm *tmv = localtime(&t);
		if (tmv) strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", tmv);
		std::string o = "VK-XPU 2.0 hardware report\r\nGenerated: " + std::string(when) + "\r\n";
		o += "\r\n==================== CPU ====================\r\n" + itemsToText(info_.cpu());
		o += "\r\n==================== FEATURES ====================\r\n" + itemsToText(info_.features());
		o += "\r\n==================== MAINBOARD ====================\r\n" + itemsToText(info_.mainboard());
		o += "\r\n==================== MEMORY ====================\r\n" + itemsToText(info_.memory());
		o += "\r\n==================== GRAPHICS ====================\r\n" + itemsToText(info_.graphics());
		o += "\r\n==================== STORAGE ====================\r\n" + itemsToText(info_.storage());
		o += "\r\n==================== NETWORK ====================\r\n" + itemsToText(info_.network());
		o += "\r\n==================== SYSTEM ====================\r\n" + itemsToText(info_.system());
		if (bench_.state() == Bench::Done)
			o += fmt("\r\n==================== BENCH ====================\r\n  Single thread  %.1f M iterations/s\r\n"
				"  Multi thread   %.1f M iterations/s  (%d threads)\r\n", bench_.single(), bench_.multi(), bench_.threads());
		return o;
	}

	void saveReport() {
		char dir[MAX_PATH] = {};
		if (FAILED(SHGetFolderPathA(NULL, CSIDL_DESKTOPDIRECTORY, NULL, 0, dir)) || !dir[0]) {
			const char *up = getenv("USERPROFILE");
			snprintf(dir, sizeof(dir), "%s", up ? up : ".");
		}
		SYSTEMTIME st;
		GetLocalTime(&st);
		std::string path = fmt("%s\\VK-XPU-Report-%04d%02d%02d-%02d%02d%02d.txt", dir, st.wYear, st.wMonth, st.wDay,
			st.wHour, st.wMinute, st.wSecond);
		std::string rep = buildReport();
		FILE *f = fopen(path.c_str(), "wb");
		if (!f) { aboutMsg_ = "Could not write " + path; return; }
		fwrite(rep.data(), 1, rep.size(), f);
		fclose(f);
		aboutMsg_ = "Saved: " + path;
	}

	void copyReport() {
		std::string rep = buildReport();
		if (!OpenClipboard(hwnd_)) { aboutMsg_ = "Could not open the clipboard"; return; }
		EmptyClipboard();
		HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, rep.size() + 1);
		if (g) {
			void *p = GlobalLock(g);
			if (p) {
				memcpy(p, rep.c_str(), rep.size() + 1);
				GlobalUnlock(g);
				if (SetClipboardData(CF_TEXT, g)) aboutMsg_ = "Report copied to the clipboard";
				else { GlobalFree(g); aboutMsg_ = "Clipboard refused the data"; }
			} else {
				GlobalFree(g);
			}
		}
		CloseClipboard();
	}

	/* ---------------------------------------------------------------- */
	/* actions                                                           */
	/* ---------------------------------------------------------------- */

	static void sliderValue(int id, double lo, double hi, double f, int &out) {
		(void)id;
		out = static_cast<int>(lo + f * (hi - lo) + 0.5);
	}

	void act(int id, const std::string &arg, int idx, double frac, double lo, double hi) {
		switch (id) {
			case A_GLOBAL: cfg_.globalOn = !cfg_.globalOn; changed(); break;
			case A_APP:    vk::setAppRule(cfg_, arg, !vk::appEnabled(cfg_, arg)); changed(); break;
			case A_DEFPOLICY: cfg_.defaultShow = (idx == 0); changed(); break;
			case A_APPS: {
				if (idx == 2) { refreshApps(); rebuild(); InvalidateRect(hwnd_, NULL, FALSE); break; }
				for (size_t i = 0; i < listedApps_.size(); i++) vk::setAppRule(cfg_, listedApps_[i], idx == 0);
				changed();
				break;
			}
			case A_METRIC: {
				int m = atoi(arg.c_str());
				if (m >= 0 && m < vk::M_COUNT) cfg_.setMetric(m, !cfg_.metricOn(m));
				changed();
				break;
			}
			case A_THEME:    cfg_.theme = idx; changed(); break;
			case A_ACCENT:   cfg_.accent = idx - 1; changed(); break;
			case A_OPACITY:  sliderValue(id, lo, hi, frac, cfg_.opacity); changed(false); break;
			case A_SCALE:    sliderValue(id, lo, hi, frac, cfg_.scale); changed(false); break;
			case A_BG:       sliderValue(id, lo, hi, frac, cfg_.bgAlpha); changed(false); break;
			case A_FONT:     cfg_.font = idx; changed(); break;
			case A_INTERVAL: cfg_.interval = vk::kIntervals[vk::clampi(idx, 0, vk::kIntervalCount - 1)]; changed(); break;
			case A_BARS:     cfg_.bars = !cfg_.bars; changed(); break;
			case A_STATUS:   cfg_.statusColors = !cfg_.statusColors; changed(); break;
			case A_LOCK:     if (cfg_.pin >= 0) { cfg_.pin = -1; cfg_.locked = false; } else cfg_.locked = !cfg_.locked; changed(); break;
			case A_SNAP:     ov_.snap(idx >= 4 ? -1 : idx); break;
			case A_TRAY:     cfg_.closeToTray = !cfg_.closeToTray; changed(); break;
			case A_RESET: {
				vk::OverlaySettings d;
				cfg_.theme = d.theme; cfg_.accent = d.accent; cfg_.opacity = d.opacity; cfg_.scale = d.scale;
				cfg_.bgAlpha = d.bgAlpha; cfg_.font = d.font; cfg_.interval = d.interval; cfg_.bars = d.bars;
				cfg_.statusColors = d.statusColors; cfg_.metrics = d.metrics;
				changed();
				break;
			}
			case A_ADMIN: restartAsAdmin(); break;
			case A_BENCH: bench_.start(); rebuild(); InvalidateRect(hwnd_, NULL, FALSE); break;
			case A_REPORT:
				if (idx == 0) saveReport();
				else if (idx == 1) copyReport();
				else ShellExecuteA(hwnd_, "open", settingsDir().c_str(), NULL, NULL, SW_SHOWNORMAL);
				if (tab_ == T_ABOUT) rebuild();
				InvalidateRect(hwnd_, NULL, FALSE);
				break;
		}
	}

	/* ---------------------------------------------------------------- */
	/* window plumbing                                                   */
	/* ---------------------------------------------------------------- */

	static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l) {
		MainWindow *self = NULL;
		if (m == WM_NCCREATE) {
			self = static_cast<MainWindow *>(reinterpret_cast<CREATESTRUCTA *>(l)->lpCreateParams);
			self->hwnd_ = h;
			SetWindowLongPtrA(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
		} else {
			self = reinterpret_cast<MainWindow *>(GetWindowLongPtrA(h, GWLP_USERDATA));
		}
		return self ? self->handle(m, w, l) : DefWindowProcA(h, m, w, l);
	}

	HFONT makeFont(int px, int weight) {
		return CreateFontA(-S(px), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
			OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
			DEFAULT_PITCH | FF_DONTCARE, "Segoe UI");
	}

	void makeFonts() {
		fTitle_ = makeFont(24, FW_BOLD);
		fHero_ = makeFont(19, FW_SEMIBOLD);
		fBody_ = makeFont(14, FW_NORMAL);
		fSmall_ = makeFont(12, FW_NORMAL);
		fSection_ = makeFont(12, FW_BOLD);
		fBig_ = makeFont(28, FW_BOLD);
	}

	void darkTitleBar() {
		HMODULE m = LoadLibraryA("dwmapi.dll");
		if (!m) return;
		typedef HRESULT(WINAPI * Fn)(HWND, DWORD, LPCVOID, DWORD);
		Fn f = reinterpret_cast<Fn>(reinterpret_cast<void *>(GetProcAddress(m, "DwmSetWindowAttribute")));
		if (f) {
			BOOL v = TRUE;
			f(hwnd_, 20, &v, sizeof(v));
			f(hwnd_, 19, &v, sizeof(v));
		}
	}

	bool liveTab() const { return tab_ == T_CPU || tab_ == T_MEMORY || tab_ == T_OVERLAY || (tab_ == T_BENCH); }

	LRESULT handle(UINT m, WPARAM w, LPARAM l) {
		if (taskbarMsg_ && m == taskbarMsg_) { addTray(); return 0; } /* Explorer restarted */
		switch (m) {
			case WM_CREATE:
				taskbarMsg_ = RegisterWindowMessageA("TaskbarCreated");
				loadSettings();
				makeFonts();
				darkTitleBar();
				info_.tick();
				ov_.create(hInst_, hwnd_, &cfg_, iconOverlay_);
				ov_.sensors().fps().start();
				registerHotkeys();
				addTray();
				refreshApps();
				rebuild();
				SetTimer(hwnd_, 1, 1000, NULL);
				return 0;

			case WM_ERASEBKGND:
				return 1;

			case WM_SIZE:
				relayout();
				InvalidateRect(hwnd_, NULL, FALSE);
				return 0;

			case WM_GETMINMAXINFO: {
				MINMAXINFO *mm = reinterpret_cast<MINMAXINFO *>(l);
				mm->ptMinTrackSize.x = S(860);
				mm->ptMinTrackSize.y = S(480);
				return 0;
			}

			case WM_PAINT: {
				PAINTSTRUCT ps;
				HDC hdc = BeginPaint(hwnd_, &ps);
				RECT rc;
				GetClientRect(hwnd_, &rc);
				int W = rc.right, H = rc.bottom;
				if (W > 0 && H > 0) {
					HDC mem = CreateCompatibleDC(hdc);
					HBITMAP bmp = CreateCompatibleBitmap(hdc, W, H);
					HGDIOBJ old = SelectObject(mem, bmp);
					paint(mem, W, H);
					BitBlt(hdc, 0, 0, W, H, mem, 0, 0, SRCCOPY);
					SelectObject(mem, old);
					DeleteObject(bmp);
					DeleteDC(mem);
				}
				EndPaint(hwnd_, &ps);
				return 0;
			}

			case WM_TIMER:
				if (w != 1) return 0;
				info_.tick();
				if (IsWindowVisible(hwnd_) && !IsIconic(hwnd_)) {
					if (!dragging_) {
						if (tab_ == T_OVERLAY && GetTickCount() - appsTick_ > 2000) refreshApps();
						if (liveTab()) rebuild();
					}
					InvalidateRect(hwnd_, NULL, FALSE);
				}
				return 0;

			case WM_HOTKEY:
				if (w == 1) { cfg_.globalOn = !cfg_.globalOn; changed(); }
				else if (w == 2) { if (cfg_.pin >= 0) { cfg_.pin = -1; cfg_.locked = false; } else cfg_.locked = !cfg_.locked; changed(); }
				else if (w == 3) toggleLastApp();
				else if (w == 4) { static const int order[4] = {1, 3, 2, 0}; int cur = 0; for (int i = 0; i < 4; i++) if (order[i] == cfg_.pin) cur = i + 1; ov_.snap(order[cur % 4]); }
				return 0;

			case WM_VK_TRAY:
				if (LOWORD(l) == WM_LBUTTONUP || LOWORD(l) == WM_LBUTTONDBLCLK) showMain();
				else if (LOWORD(l) == WM_RBUTTONUP) {
					POINT pt;
					GetCursorPos(&pt);
					showMenu(pt.x, pt.y);
				}
				return 0;

			case WM_VK_SHOW:
				showMain();
				return 0;

			case WM_VK_OVERLAY_CHANGED:
				saveSettings();
				if (tab_ == T_OVERLAY) { rebuild(); InvalidateRect(hwnd_, NULL, FALSE); }
				return 0;

			case WM_VK_OVERLAY_OPEN:
				showMain();
				selectTab(T_OVERLAY);
				return 0;

			case WM_VK_OVERLAY_MENU:
				showMenu(static_cast<int>(static_cast<short>(w)), static_cast<int>(static_cast<short>(l)));
				return 0;

			case WM_MOUSEMOVE: {
				int x = static_cast<short>(LOWORD(l)), y = static_cast<short>(HIWORD(l));
				if (dragging_) { dragTo(x); return 0; }
				int hv = hitTab(x, y);
				if (!tracking_) {
					TRACKMOUSEEVENT tme;
					tme.cbSize = sizeof(tme);
					tme.dwFlags = TME_LEAVE;
					tme.hwndTrack = hwnd_;
					tme.dwHoverTime = 0;
					TrackMouseEvent(&tme);
					tracking_ = true;
				}
				int hi = hv >= 0 ? -1 : hitAt(x, y);
				int nid = hi >= 0 ? hits_[hi].id : 0;
				int nidx = hi >= 0 ? hits_[hi].idx : -1;
				std::string narg = hi >= 0 ? hits_[hi].arg : std::string();
				if (hv != hover_ || nid != hoverId_ || nidx != hoverIdx_ || narg != hoverArg_) {
					hover_ = hv; hoverId_ = nid; hoverIdx_ = nidx; hoverArg_ = narg;
					InvalidateRect(hwnd_, NULL, FALSE);
				}
				return 0;
			}

			case WM_MOUSELEAVE:
				tracking_ = false;
				if (hover_ != -1 || hoverId_ != 0) {
					hover_ = -1; hoverId_ = 0; hoverIdx_ = -1; hoverArg_.clear();
					InvalidateRect(hwnd_, NULL, FALSE);
				}
				return 0;

			case WM_SETCURSOR:
				if (LOWORD(l) == HTCLIENT && (hover_ >= 0 || hoverId_ != 0)) {
					SetCursor(LoadCursorA(NULL, IDC_HAND));
					return TRUE;
				}
				break;

			case WM_LBUTTONDOWN: {
				int x = static_cast<short>(LOWORD(l)), y = static_cast<short>(HIWORD(l));
				int t = hitTab(x, y);
				if (t >= 0) { selectTab(t); return 0; }
				int hi = hitAt(x, y);
				if (hi < 0) return 0;
				Hit h = hits_[hi];
				if (h.slider) {
					dragging_ = true;
					dragHit_ = h;
					SetCapture(hwnd_);
					dragTo(x);
				} else {
					act(h.id, h.arg, h.idx, 0.0, 0.0, 1.0);
				}
				return 0;
			}

			case WM_LBUTTONUP:
				if (dragging_) {
					dragging_ = false;
					ReleaseCapture();
					saveSettings();
					rebuild();
					InvalidateRect(hwnd_, NULL, FALSE);
				}
				return 0;

			case WM_MOUSEWHEEL: {
				int delta = static_cast<short>(HIWORD(w));
				scrollBy(-delta * S(70) / 120);
				return 0;
			}

			case WM_KEYDOWN:
				switch (w) {
					case VK_DOWN:  scrollBy(S(48)); break;
					case VK_UP:    scrollBy(-S(48)); break;
					case VK_NEXT:  scrollBy(viewHeight()); break;
					case VK_PRIOR: scrollBy(-viewHeight()); break;
					case VK_HOME:  scrollBy(-1000000); break;
					case VK_END:   scrollBy(1000000); break;
					case VK_RIGHT: selectTab((tab_ + 1) % kTabCount); break;
					case VK_LEFT:  selectTab((tab_ + kTabCount - 1) % kTabCount); break;
				}
				return 0;

			case WM_CLOSE:
				if (cfg_.closeToTray && !exiting_) { ShowWindow(hwnd_, SW_HIDE); return 0; }
				DestroyWindow(hwnd_);
				return 0;

			case WM_DESTROY:
				KillTimer(hwnd_, 1);
				saveSettings();
				for (int i = 1; i <= 4; i++) UnregisterHotKey(hwnd_, i);
				removeTray();
				ov_.sensors().fps().stop();
				ov_.destroy();
				DeleteObject(fTitle_);
				DeleteObject(fHero_);
				DeleteObject(fBody_);
				DeleteObject(fSmall_);
				DeleteObject(fSection_);
				DeleteObject(fBig_);
				PostQuitMessage(0);
				return 0;
		}
		return DefWindowProcA(hwnd_, m, w, l);
	}

	/* ---------------- tabs ---------------- */

	RECT tabRect(int i, int W) const {
		int m = margin();
		int tw = (W - 2 * m) / kTabCount;
		RECT r;
		r.left = m + i * tw;
		r.right = r.left + tw;
		r.top = S(84);
		r.bottom = S(124);
		return r;
	}

	int hitTab(int x, int y) const {
		RECT rc;
		GetClientRect(hwnd_, &rc);
		for (int i = 0; i < kTabCount; i++) {
			RECT r = tabRect(i, rc.right);
			if (x >= r.left && x < r.right && y >= r.top && y < r.bottom) return i;
		}
		return -1;
	}

	void selectTab(int t) {
		if (t == tab_) return;
		tab_ = t;
		scroll_ = 0;
		if (tab_ == T_OVERLAY) refreshApps();
		aboutMsg_.clear();
		rebuild();
		InvalidateRect(hwnd_, NULL, FALSE);
	}

	/* ---------------- content / scrolling ---------------- */

	int viewHeight() const {
		RECT rc;
		GetClientRect(hwnd_, &rc);
		return std::max(1, static_cast<int>(rc.bottom) - headerBottom() - footerH());
	}

	int contentWidth() const {
		RECT rc;
		GetClientRect(hwnd_, &rc);
		return static_cast<int>(rc.right) - 2 * margin() - S(8);
	}

	void scrollBy(int d) {
		scroll_ += d;
		clampScroll();
		InvalidateRect(hwnd_, NULL, FALSE);
	}

	void clampScroll() {
		int maxScroll = std::max(0, total_ - viewHeight());
		scroll_ = std::max(0, std::min(scroll_, maxScroll));
	}

	void refreshApps() {
		apps_ = listRunningApps();
		appsTick_ = GetTickCount();
	}

	/* ---------------- overlay tab ---------------- */

	std::string metricHint(int m, const Snapshot &sn) {
		FpsMonitor &fm = ov_.sensors().fps();
		switch (m) {
			case vk::M_GPU_TEMP: case vk::M_GPU_CLOCK: case vk::M_GPU_FAN: case vk::M_GPU_POWER:
				return ov_.sensors().nvidia() ? "" : "needs an NVIDIA GPU (NVML)";
			case vk::M_GPU_LOAD: return sn.gpuLoad < 0 ? "not available on this PC" : "";
			case vk::M_GPU_VRAM: return sn.vramUsedGB < 0 ? "not available on this PC" : "";
			case vk::M_CPU_TEMP: return sn.cpuTemp < 0 ? "this PC exposes no ACPI temperature sensor" : "";
			case vk::M_CPU_CLOCK: return sn.cpuClockMHz < 0 ? "not available on this PC" : "";
			case vk::M_FPS: case vk::M_FRAMETIME: case vk::M_FPS_GRAPH:
				return fm.state() == FpsMonitor::Active ? "" : "needs administrator";
		}
		return "";
	}

	Items overlayItems() {
		Items r;
		const Snapshot &sn = ov_.sensors().snap();
		FpsMonitor &fm = ov_.sensors().fps();
		const std::string target = ov_.targetExe().empty() ? std::string("-") : ov_.targetExe();

		std::string st;
		COLORREF stc;
		if (!cfg_.globalOn) { st = "OFF  -  hidden for every application"; stc = col::off; }
		else if (ov_.shown()) { st = "ON  -  showing over " + target; stc = col::green; }
		else { st = "ON  -  hidden for " + target + " (disabled in the list below)"; stc = col::amber; }
		r.push_back(master("Floating overlay", st, stc, cfg_.globalOn, A_GLOBAL));
		r.push_back(note(std::string("Hotkeys (work inside any application):  Ctrl+Alt+O  overlay on/off") +
			(hotkeyOk_[0] ? "" : " [unavailable]") + "   |   Ctrl+Alt+A  toggle for the app in front" +
			(hotkeyOk_[2] ? "" : " [unavailable]") + "   |   Ctrl+Alt+L  lock / unlock" + (hotkeyOk_[1] ? "" : " [unavailable]") + "   |   Ctrl+Alt+P  next corner" + (hotkeyOk_[3] ? "" : " [unavailable]")));

		/* ----- position ----- */
		r.push_back(section("POSITION  -  move the overlay to a screen corner"));
		r.push_back(corners("Screen corner", cfg_.pin, A_SNAP));
		r.push_back(toggle("Lock overlay", "click-through; always on while glued to a corner   (Ctrl+Alt+L)", cfg_.locked || cfg_.pin >= 0, A_LOCK));
		r.push_back(note("Free mode, unlocked: drag to move  |  drag the right edge / corner or use the mouse wheel to resize  |  right-click for the menu"));

		/* ----- applications ----- */
		r.push_back(section("APPLICATIONS  -  choose where the overlay appears"));
		{
			std::vector<std::string> o;
			o.push_back("Show overlay");
			o.push_back("Hide overlay");
			r.push_back(choice("Applications without their own setting", o, cfg_.defaultShow ? 0 : 1, A_DEFPOLICY));
		}
		{
			std::vector<std::string> o;
			o.push_back("Enable all listed");
			o.push_back("Disable all listed");
			o.push_back("Refresh list");
			r.push_back(buttons(o, A_APPS));
		}
		std::vector<std::pair<std::string, std::string> > rows;
		for (size_t i = 0; i < apps_.size(); i++) rows.push_back(std::make_pair(apps_[i].exe, apps_[i].title));
		for (size_t i = 0; i < cfg_.rules.size(); i++) {
			bool found = false;
			for (size_t k = 0; k < rows.size(); k++) if (vk::iequals(rows[k].first, cfg_.rules[i].exe)) found = true;
			if (!found) rows.push_back(std::make_pair(cfg_.rules[i].exe, std::string("not running")));
		}
		listedApps_.clear();
		for (size_t i = 0; i < rows.size(); i++) {
			const std::string &exe = rows[i].first;
			listedApps_.push_back(exe);
			std::string sub = rows[i].second;
			if (vk::iequals(exe, ov_.targetExe())) sub = "IN FRONT   " + sub;
			r.push_back(toggle(exe, sub, vk::appEnabled(cfg_, exe), A_APP, exe));
		}

		/* ----- metrics ----- */
		r.push_back(section("INFORMATION SHOWN ON THE OVERLAY"));
		for (int i = 0; i < vk::M_COUNT; i++)
			r.push_back(toggle(vk::kMetricNames[i], metricHint(i, sn), cfg_.metricOn(i), A_METRIC, fmt("%d", i)));

		/* ----- appearance ----- */
		r.push_back(section("APPEARANCE"));
		{
			std::vector<std::string> tn;
			std::vector<COLORREF> td;
			for (int i = 0; i < vk::kThemeCount; i++) { tn.push_back(vk::kThemes[i].name); td.push_back(toColorRef(vk::kThemes[i].accent)); }
			r.push_back(choice("Color theme", tn, cfg_.theme, A_THEME, td));
		}
		{
			std::vector<COLORREF> c;
			c.push_back(toColorRef(vk::kThemes[cfg_.theme].accent));
			for (int i = 0; i < vk::kAccentCount; i++) c.push_back(toColorRef(vk::kAccents[i]));
			r.push_back(swatches("Accent color (title, bars, graph)  -  first swatch follows the theme", c, cfg_.accent + 1, A_ACCENT, true));
		}
		r.push_back(slider("Opacity", fmt("%d %%", cfg_.opacity), cfg_.opacity, 30, 100, A_OPACITY));
		r.push_back(slider("Size", fmt("%d %%", cfg_.scale), cfg_.scale, 50, 250, A_SCALE));
		r.push_back(slider("Backdrop (0 = text only, no box)", fmt("%d %%", cfg_.bgAlpha), cfg_.bgAlpha, 0, 90, A_BG));
		{
			std::vector<std::string> o;
			for (int i = 0; i < vk::kFontCount; i++) o.push_back(vk::kFontNames[i]);
			r.push_back(choice("Font", o, cfg_.font, A_FONT));
		}
		{
			std::vector<std::string> o;
			o.push_back("250 ms"); o.push_back("500 ms"); o.push_back("1 second");
			int sel = 1;
			for (int i = 0; i < vk::kIntervalCount; i++) if (vk::kIntervals[i] == cfg_.interval) sel = i;
			r.push_back(choice("Refresh interval", o, sel, A_INTERVAL));
		}
		r.push_back(toggle("Color values by load", "green / amber / red instead of the theme colors", cfg_.statusColors, A_STATUS));

		/* ----- window ----- */
		r.push_back(section("BEHAVIOR"));
		r.push_back(toggle("Keep running in the tray when this window is closed", "overlay and hotkeys stay active", cfg_.closeToTray, A_TRAY));
		{
			std::vector<std::string> o;
			o.push_back("Reset appearance");
			r.push_back(buttons(o, A_RESET));
		}

		/* ----- fps ----- */
		r.push_back(section("FPS CAPTURE"));
		r.push_back(row("Status", fm.statusText(), fm.state() == FpsMonitor::Active ? col::green : col::amber));
		r.push_back(row("Application in front", target));
		if (sn.fps >= 0) r.push_back(row("Frame rate", fmt("%.0f fps   |   %.1f ms", sn.fps, sn.frameMs), col::green));
		if (fm.state() == FpsMonitor::NeedsAdmin) {
			std::vector<std::string> o;
			o.push_back("Restart as administrator");
			r.push_back(buttons(o, A_ADMIN));
		}
		r.push_back(note("FPS is measured from the Present() calls of DirectX 9/10/11/12 applications (VK-XPU runs as administrator for this)."));
		r.push_back(note("Vulkan / OpenGL-only games are not counted. Exclusive-fullscreen games hide every overlay: use borderless / windowed mode."));
		return r;
	}

	/* ---------------- bench / about tabs ---------------- */

	Items benchItems() {
		Items r;
		r.push_back(section("CPU BENCHMARK"));
		r.push_back(note("Runs a fixed integer + floating-point workload for 2 seconds on one thread, then for 2 seconds on every thread."));
		std::vector<std::string> o;
		o.push_back(bench_.running() ? "Running..." : "Run benchmark");
		r.push_back(buttons(o, A_BENCH, !bench_.running()));
		if (bench_.state() == Bench::Single) r.push_back(row("Status", "Single-thread test running...", col::amber));
		if (bench_.state() == Bench::Multi) r.push_back(row("Status", fmt("Multi-thread test running on %d threads...", bench_.threads()), col::amber));
		if (bench_.state() == Bench::Done || bench_.state() == Bench::Multi) {
			r.push_back(section("RESULT"));
			r.push_back(row("Single thread", fmt("%.1f  M iterations / s", bench_.single()), col::green));
			if (bench_.state() == Bench::Done) {
				r.push_back(row("Multi thread", fmt("%.1f  M iterations / s   (%d threads)", bench_.multi(), bench_.threads()), col::green));
				if (bench_.single() > 0)
					r.push_back(row("Multi-thread scaling", fmt("%.2f x   (ideal: %d x)", bench_.multi() / bench_.single(), bench_.threads())));
			}
		}
		r.push_back(note("Scores are only comparable between runs of this tool. Close other programs first for stable numbers."));
		return r;
	}

	Items aboutItems() {
		Items r;
		r.push_back(section("VK-XPU"));
		r.push_back(row("Version", "2.0"));
		r.push_back(row("Build", std::string(__DATE__) + "  " + __TIME__));
		r.push_back(row("Run mode", isElevated() ? "Administrator" : "Standard user"));
		r.push_back(row("Settings file", settingsFile()));
		r.push_back(section("HARDWARE REPORT"));
		r.push_back(note("Document this PC: a complete text report of every tab (CPU, mainboard, memory, graphics, storage, network, system)."));
		{
			std::vector<std::string> o;
			o.push_back("Save report to Desktop"); o.push_back("Copy report"); o.push_back("Open settings folder");
			r.push_back(buttons(o, A_REPORT));
		}
		if (!aboutMsg_.empty()) r.push_back(row("Result", aboutMsg_, col::green));
		r.push_back(note("The report contains serial numbers and MAC addresses - check it before sharing it."));
		r.push_back(section("TABS"));
		r.push_back(row("CPU / Features", "processor identity, clocks, caches, per-thread load, instruction sets"));
		r.push_back(row("Mainboard", "system, motherboard and BIOS / UEFI identification (SMBIOS)"));
		r.push_back(row("Memory", "usage, virtual memory and every installed module"));
		r.push_back(row("Graphics / Storage / Network / System", "adapters, displays, disks, volumes, NICs, Windows"));
		r.push_back(row("Bench", "single- and multi-thread CPU benchmark"));
		r.push_back(row("Overlay", "floating always-on-top performance panel with per-application control"));
		return r;
	}

	void rebuild() {
		switch (tab_) {
			case T_CPU:      items_ = info_.cpu(); break;
			case T_FEATURES: items_ = info_.features(); break;
			case T_BOARD:    items_ = info_.mainboard(); break;
			case T_MEMORY:   items_ = info_.memory(); break;
			case T_GRAPHICS: items_ = info_.graphics(); break;
			case T_STORAGE:  items_ = info_.storage(); break;
			case T_NETWORK:  items_ = info_.network(); break;
			case T_SYSTEM:   items_ = info_.system(); break;
			case T_BENCH:    items_ = benchItems(); break;
			case T_OVERLAY:  items_ = overlayItems(); break;
			default:         items_ = aboutItems(); break;
		}
		relayout();
	}

	int chipsLayout(const Item &it, HDC dc, int width, std::vector<RECT> *out) {
		HGDIOBJ of = SelectObject(dc, fSmall_);
		int x = 0, y = 0, gap = S(8), ch = S(30);
		for (size_t i = 0; i < it.chips.size(); i++) {
			SIZE sz;
			GetTextExtentPoint32A(dc, it.chips[i].c_str(), static_cast<int>(it.chips[i].size()), &sz);
			int cw = sz.cx + S(28);
			if (x > 0 && x + cw > width) { x = 0; y += ch + gap; }
			if (out) {
				RECT r = {x, y, x + cw, y + ch};
				out->push_back(r);
			}
			x += cw + gap;
		}
		SelectObject(dc, of);
		return it.chips.empty() ? 0 : y + ch + gap;
	}

	int itemHeight(const Item &it, HDC dc, int width) {
		switch (it.kind) {
			case KHero:    return S(112) + S(8);
			case KSection: return S(46);
			case KRow:     return S(32);
			case KBar:     return S(44);
			case KChips:   return chipsLayout(it, dc, width, NULL) + S(4);
			case KMaster:  return S(84);
			case KToggle:  return S(40);
			case KSlider:  return S(52);
			case KButtons: return S(46);
			case KChoice:  return S(70);
			case KSwatches:return S(66);
			case KNote:    return S(26);
			case KCorners: return S(158);
		}
		return 0;
	}

	void relayout() {
		if (!hwnd_) return;
		HDC dc = GetDC(hwnd_);
		int width = contentWidth();
		heights_.assign(items_.size(), 0);
		total_ = S(16);
		for (size_t i = 0; i < items_.size(); i++) {
			heights_[i] = itemHeight(items_[i], dc, width);
			total_ += heights_[i];
		}
		total_ += S(24);
		ReleaseDC(hwnd_, dc);
		clampScroll();
	}

	/* ---------------- hit testing ---------------- */

	struct Hit {
		RECT r;
		int id, idx;
		std::string arg;
		bool slider;
		int tx, tw;
		double lo, hi;
		Hit() : id(0), idx(0), slider(false), tx(0), tw(1), lo(0), hi(1) { r.left = r.top = r.right = r.bottom = 0; }
	};

	void addHit(int x, int y, int w, int h, int id, const std::string &arg, int idx) {
		Hit hit;
		hit.r.left = x; hit.r.right = x + w;
		hit.r.top = std::max(y, curTop_); hit.r.bottom = std::min(y + h, curBottom_);
		if (hit.r.bottom <= hit.r.top) return;
		hit.id = id; hit.arg = arg; hit.idx = idx;
		hits_.push_back(hit);
	}

	int hitAt(int x, int y) const {
		for (int i = static_cast<int>(hits_.size()) - 1; i >= 0; i--) {
			const RECT &r = hits_[i].r;
			if (x >= r.left && x < r.right && y >= r.top && y < r.bottom) return i;
		}
		return -1;
	}

	void dragTo(int x) {
		double f = static_cast<double>(x - dragHit_.tx) / std::max(1, dragHit_.tw);
		f = std::max(0.0, std::min(1.0, f));
		act(dragHit_.id, dragHit_.arg, 0, f, dragHit_.lo, dragHit_.hi);
	}

	bool isHover(int id, const std::string &arg, int idx) const {
		return hoverId_ == id && hoverIdx_ == idx && hoverArg_ == arg;
	}

	/* ---------------- painting ---------------- */

	void paint(HDC dc, int W, int H) {
		Painter p(dc);
		p.rect(0, 0, W, H, col::bg);

		hits_.clear();
		curTop_ = headerBottom();
		curBottom_ = H - footerH();
		drawContent(p, dc, W, H);
		drawTop(p, dc, W);
		drawFooter(p, W, H);
		drawScrollThumb(p, W, H);
	}

	void drawContent(Painter &p, HDC dc, int W, int H) {
		int x = margin();
		int w = contentWidth();
		int top = headerBottom();
		int bottom = H - footerH();
		int y = top + S(16) - scroll_;
		int parity = 0;

		for (size_t i = 0; i < items_.size(); i++) {
			const Item &it = items_[i];
			int h = heights_[i];
			if (it.kind == KSection) parity = 0;
			bool visible = (y + h > top) && (y < bottom);
			if (visible) {
				switch (it.kind) {
					case KHero:    drawHero(p, it, x, y, w); break;
					case KSection: drawSection(p, it, x, y, w); break;
					case KRow:     drawRow(p, it, x, y, w, parity % 2 == 1); break;
					case KBar:     drawBar(p, it, x, y, w); break;
					case KChips:   drawChips(p, dc, it, x, y, w); break;
					case KMaster:  drawMaster(p, it, x, y, w); break;
					case KToggle:  drawToggle(p, it, x, y, w); break;
					case KSlider:  drawSlider(p, it, x, y, w); break;
					case KButtons: drawButtons(p, dc, it, x, y, w); break;
					case KChoice:  drawChoice(p, dc, it, x, y, w); break;
					case KSwatches:drawSwatches(p, it, x, y, w); break;
					case KCorners: drawCorners(p, it, x, y, w); break;
					case KNote:    p.text(it.a, fSmall_, col::dim, x + S(4), y, w - S(8), S(24), DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS); break;
				}
			}
			if (it.kind == KRow) parity++;
			y += h;
		}
		(void)W;
	}

	void drawHero(Painter &p, const Item &it, int x, int y, int w) {
		int h = S(112);
		p.round(x, y, w, h, S(12), col::card);
		p.rect(x, y + S(14), S(4), S(40), it.color); /* accent edge */
		int pad = S(24);
		p.text(it.a, fHero_, col::text, x + pad, y + S(14), w - 2 * pad, S(28),
			DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS);
		p.text(it.b, fSmall_, col::dim, x + pad, y + S(44), w - 2 * pad, S(18),
			DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS);

		p.text("CPU LOAD", fSection_, col::dim, x + pad, y + S(70), S(120), S(16), DT_LEFT | DT_VCENTER);
		p.text(it.c, fSection_, it.color, x + w - pad - S(80), y + S(70), S(80), S(16),
			DT_RIGHT | DT_VCENTER);

		int bw = w - 2 * pad;
		int by = y + S(90);
		p.round(x + pad, by, bw, S(10), S(5), col::track);
		int fw = static_cast<int>(bw * it.frac);
		if (fw > S(10)) p.round(x + pad, by, fw, S(10), S(5), it.color);
		else if (fw > 0) p.round(x + pad, by, S(10), S(10), S(5), it.color);
	}

	void drawSection(Painter &p, const Item &it, int x, int y, int w) {
		p.round(x, y + S(24), S(4), S(16), S(2), col::accent);
		p.text(it.a, fSection_, col::accent, x + S(14), y + S(22), w - S(14), S(20),
			DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS);
	}

	void drawRow(Painter &p, const Item &it, int x, int y, int w, bool alt) {
		p.rect(x, y, w, S(32), alt ? col::cardAlt : col::card);
		int keyW = std::min(S(260), w * 45 / 100);
		p.text(it.a, fBody_, col::dim, x + S(16), y, keyW - S(16), S(32), DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS);
		p.text(it.b, fBody_, it.color, x + keyW + S(8), y, w - keyW - S(24), S(32),
			DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS);
	}

	void drawBar(Painter &p, const Item &it, int x, int y, int w) {
		int h = S(40);
		p.round(x, y, w, h, S(8), col::card);
		int pad = S(16);
		p.text(it.a, fBody_, col::text, x + pad, y + S(5), w / 2 - pad, S(18), DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS);
		p.text(it.b, fSmall_, col::dim, x + w / 2, y + S(5), w / 2 - pad, S(18), DT_RIGHT | DT_VCENTER | DT_END_ELLIPSIS);
		int bw = w - 2 * pad;
		int by = y + S(28);
		p.round(x + pad, by, bw, S(6), S(3), col::track);
		int fw = static_cast<int>(bw * it.frac);
		if (fw > S(6)) p.round(x + pad, by, fw, S(6), S(3), it.color);
		else if (fw > 0) p.round(x + pad, by, S(6), S(6), S(3), it.color);
	}

	void drawChips(Painter &p, HDC dc, const Item &it, int x, int y, int w) {
		std::vector<RECT> rects;
		chipsLayout(it, dc, w, &rects);
		for (size_t i = 0; i < rects.size() && i < it.chips.size(); i++) {
			const RECT &r = rects[i];
			int cw = r.right - r.left, ch = r.bottom - r.top;
			p.round(x + r.left, y + r.top, cw, ch, ch / 2, it.chipsOn ? col::accentD : col::card);
			p.text(it.chips[i], fSmall_, it.chipsOn ? col::accent : col::off,
				x + r.left, y + r.top, cw, ch, DT_CENTER | DT_VCENTER);
		}
	}

	void drawSwitch(Painter &p, int x, int y, int w, int h, bool on, bool enabled) {
		COLORREF track = on ? (enabled ? col::accent : col::accentD) : col::track;
		p.round(x, y, w, h, h / 2, track);
		int k = h - S(6);
		int kx = on ? x + w - k - S(3) : x + S(3);
		p.round(kx, y + S(3), k, k, k / 2, on ? RGB(255, 255, 255) : col::dim);
	}

	void drawMaster(Painter &p, const Item &it, int x, int y, int w) {
		int h = S(76);
		bool hv = isHover(it.id, it.arg, 0);
		p.round(x, y, w, h, S(14), hv ? col::cardAlt : col::card);
		p.rect(x, y + S(16), S(4), h - S(32), it.on ? col::accent : col::off);
		p.text(it.a, fHero_, col::text, x + S(24), y + S(12), w - S(140), S(28), DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS);
		p.text(it.b, fBody_, it.color, x + S(24), y + S(42), w - S(140), S(22), DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS);
		int sw = S(64), sh = S(32);
		drawSwitch(p, x + w - S(24) - sw, y + (h - sh) / 2, sw, sh, it.on, true);
		p.text(it.on ? "ON" : "OFF", fSection_, it.on ? col::accent : col::off, x + w - S(24) - sw - S(50), y, S(40), h, DT_RIGHT | DT_VCENTER);
		addHit(x, y, w, h, it.id, it.arg, 0);
	}

	void drawToggle(Painter &p, const Item &it, int x, int y, int w) {
		int h = S(36);
		bool hv = isHover(it.id, it.arg, 0);
		p.round(x, y, w, h, S(8), hv ? col::cardAlt : col::card);
		int sw = S(40), sh = S(20);
		int sx = x + w - S(16) - sw;
		p.text(it.a, fBody_, it.enabled ? col::text : col::off, x + S(16), y, w * 38 / 100, h, DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS);
		int subX = x + w * 38 / 100 + S(24);
		p.text(it.b, fSmall_, col::dim, subX, y, sx - subX - S(12), h, DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS);
		drawSwitch(p, sx, y + (h - sh) / 2, sw, sh, it.on, it.enabled);
		addHit(x, y, w, h, it.id, it.arg, 0);
	}

	void drawSlider(Painter &p, const Item &it, int x, int y, int w) {
		int h = S(46);
		p.round(x, y, w, h, S(8), col::card);
		p.text(it.a, fBody_, col::text, x + S(16), y + S(4), w / 2, S(20), DT_LEFT | DT_VCENTER);
		p.text(it.b, fSmall_, col::accent, x + w / 2, y + S(4), w / 2 - S(16), S(20), DT_RIGHT | DT_VCENTER);
		int tx = x + S(16), tw = w - S(32), ty = y + S(31), th = S(6);
		p.round(tx, ty, tw, th, th / 2, col::track);
		int fw = static_cast<int>(tw * it.frac);
		if (fw > 0) p.round(tx, ty, std::max(fw, th), th, th / 2, col::accent);
		int k = S(16);
		p.round(tx + fw - k / 2, ty + th / 2 - k / 2, k, k, k / 2, RGB(255, 255, 255));

		Hit hit;
		hit.r.left = x; hit.r.right = x + w;
		hit.r.top = std::max(y + S(22), curTop_); hit.r.bottom = std::min(y + h, curBottom_);
		if (hit.r.bottom <= hit.r.top) return;
		hit.id = it.id; hit.slider = true; hit.tx = tx; hit.tw = tw; hit.lo = it.lo; hit.hi = it.hi;
		hits_.push_back(hit);
	}

	void drawButtons(Painter &p, HDC dc, const Item &it, int x, int y, int w) {
		int bx = x, bh = S(34), by = y + S(4);
		for (size_t i = 0; i < it.opts.size(); i++) {
			HGDIOBJ of = SelectObject(dc, fBody_);
			SIZE sz;
			GetTextExtentPoint32A(dc, it.opts[i].c_str(), static_cast<int>(it.opts[i].size()), &sz);
			SelectObject(dc, of);
			int bw = sz.cx + S(36);
			bool hv = it.enabled && isHover(it.id, "", static_cast<int>(i));
			p.round(bx, by, bw, bh, S(8), !it.enabled ? col::card : (hv ? col::accent : col::accentD));
			p.text(it.opts[i], fBody_, !it.enabled ? col::off : (hv ? col::bg : col::accent), bx, by, bw, bh, DT_CENTER | DT_VCENTER);
			if (it.enabled) addHit(bx, by, bw, bh, it.id, "", static_cast<int>(i));
			bx += bw + S(10);
			if (bx > x + w) break;
		}
	}

	void drawChoice(Painter &p, HDC dc, const Item &it, int x, int y, int w) {
		p.text(it.a, fSection_, col::dim, x + S(4), y + S(4), w, S(20), DT_LEFT | DT_VCENTER);
		int sx = x, sy = y + S(30), sh = S(32);
		for (size_t i = 0; i < it.opts.size(); i++) {
			HGDIOBJ of = SelectObject(dc, fBody_);
			SIZE sz;
			GetTextExtentPoint32A(dc, it.opts[i].c_str(), static_cast<int>(it.opts[i].size()), &sz);
			SelectObject(dc, of);
			bool dot = i < it.sw.size();
			int bw = sz.cx + S(28) + (dot ? S(20) : 0);
			bool selc = static_cast<int>(i) == it.sel;
			bool hv = isHover(it.id, "", static_cast<int>(i));
			p.round(sx, sy, bw, sh, S(8), selc ? col::accent : (hv ? col::cardAlt : col::card));
			int tx = sx;
			if (dot) {
				p.round(sx + S(12), sy + (sh - S(10)) / 2, S(10), S(10), S(5), it.sw[i]);
				tx += S(20);
			}
			p.text(it.opts[i], fBody_, selc ? col::bg : col::text, tx, sy, bw - (dot ? S(20) : 0), sh, DT_CENTER | DT_VCENTER);
			addHit(sx, sy, bw, sh, it.id, "", static_cast<int>(i));
			sx += bw + S(8);
			if (sx > x + w) { sx = x; sy += sh + S(6); }
		}
	}

	/* little monitor: click a corner to glue the overlay there */
	void drawCorners(Painter &p, const Item &it, int x, int y, int w) {
		p.text(it.a, fSection_, col::dim, x + S(4), y + S(4), w, S(20), DT_LEFT | DT_VCENTER);
		int mw = S(220), mh = S(124), mx = x + S(4), my = y + S(28);
		p.round(mx, my, mw, mh, S(10), col::line);
		p.round(mx + S(3), my + S(3), mw - S(6), mh - S(6), S(8), col::bg);
		int b = S(36), inset = S(10);
		for (int i = 0; i < 4; i++) {
			int bx = (i & 1) ? mx + mw - inset - b : mx + inset;
			int by = (i & 2) ? my + mh - inset - b : my + inset;
			bool selc = it.sel == i;
			bool hv = isHover(it.id, "", i);
			p.round(bx, by, b, b, S(8), selc ? col::accent : (hv ? col::cardAlt : col::track));
			/* tiny text-lines icon, aligned like the overlay would be */
			int lw = S(18), lh = S(3);
			for (int k = 0; k < 3; k++) {
				int lx = (i & 1) ? bx + b - S(8) - lw + (k == 1 ? S(5) : 0) : bx + S(8);
				p.rect(lx, by + S(8) + k * S(8), lw - (k == 1 ? S(5) : 0), lh, selc ? col::bg : col::dim);
			}
			addHit(bx, by, b, b, it.id, "", i);
		}
		int fw = S(86), fh = S(30), fx = mx + (mw - fw) / 2, fy = my + (mh - fh) / 2;
		bool fsel = it.sel < 0, fhv = isHover(it.id, "", 4);
		p.round(fx, fy, fw, fh, S(8), fsel ? col::accent : (fhv ? col::cardAlt : col::track));
		p.text("Free (drag)", fSmall_, fsel ? col::bg : col::text, fx, fy, fw, fh, DT_CENTER | DT_VCENTER);
		addHit(fx, fy, fw, fh, it.id, "", 4);
		p.text("Click a corner: the overlay is glued there, flush with the screen edge.", fSmall_, col::dim,
			mx + mw + S(20), my + S(24), w - mw - S(40), S(20), DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS);
		p.text("Free (drag): place it anywhere, then lock it.", fSmall_, col::dim,
			mx + mw + S(20), my + S(48), w - mw - S(40), S(20), DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS);
		p.text("Ctrl+Alt+P: jump to the next corner from inside any app.", fSmall_, col::dim,
			mx + mw + S(20), my + S(72), w - mw - S(40), S(20), DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS);
	}

	void drawSwatches(Painter &p, const Item &it, int x, int y, int w) {
		p.text(it.a, fSection_, col::dim, x + S(4), y + S(4), w, S(20), DT_LEFT | DT_VCENTER);
		int sz = S(28), gap = S(12), sx = x + S(4), sy = y + S(30);
		for (size_t i = 0; i < it.sw.size(); i++) {
			bool selc = static_cast<int>(i) == it.sel;
			if (selc) p.round(sx - S(4), sy - S(4), sz + S(8), sz + S(8), (sz + S(8)) / 2, col::text);
			if (selc) p.round(sx - S(2), sy - S(2), sz + S(4), sz + S(4), (sz + S(4)) / 2, col::bg);
			p.round(sx, sy, sz, sz, sz / 2, it.sw[i]);
			if (i == 0 && it.b == "A") p.text("A", fSection_, col::bg, sx, sy, sz, sz, DT_CENTER | DT_VCENTER);
			addHit(sx, sy, sz, sz, it.id, "", static_cast<int>(i));
			sx += sz + gap;
		}
	}

	void drawTop(Painter &p, HDC dc, int W) {
		int m = margin();
		p.rect(0, 0, W, headerBottom(), col::header);
		p.rect(0, headerBottom() - 1, W, 1, col::line);

		/* avatar (the skull icon) */
		int av = S(56);
		p.round(m, S(14), av, av, S(16), col::accentD);
		int isz = S(44);
		if (iconBig_) DrawIconEx(dc, m + (av - isz) / 2, S(14) + (av - isz) / 2, iconBig_, isz, isz, 0, NULL, DI_NORMAL);
		int tx = m + av + S(16);
		p.text("VK-XPU", fTitle_, col::text, tx, S(12), S(220), S(32), DT_LEFT | DT_VCENTER);
		p.text("Processor, system & overlay monitor", fSmall_, col::dim, tx, S(46), S(320), S(18), DT_LEFT | DT_VCENTER);

		/* live load on the right */
		double ld = info_.load();
		p.text("CPU", fSection_, col::dim, W - m - S(120), S(10), S(120), S(16), DT_RIGHT | DT_VCENTER);
		p.text(fmt("%.0f%%", ld), fBig_, loadColor(ld), W - m - S(160), S(26), S(160), S(40), DT_RIGHT | DT_VCENTER);

		/* global overlay switch (always reachable) */
		{
			int bx = W - m - S(330), bw = S(140);
			bool hv = isHover(A_GLOBAL, "hdr", 0);
			p.round(bx, S(16), bw, S(50), S(12), hv ? col::cardAlt : col::card);
			p.text("OVERLAY", fSection_, col::dim, bx + S(14), S(20), S(70), S(16), DT_LEFT | DT_VCENTER);
			p.text(cfg_.globalOn ? "ON" : "OFF", fHero_, cfg_.globalOn ? col::accent : col::off, bx + S(14), S(36), S(50), S(26), DT_LEFT | DT_VCENTER);
			drawSwitch(p, bx + bw - S(14) - S(44), S(30), S(44), S(22), cfg_.globalOn, true);
			addHitRaw(bx, S(16), bw, S(50), A_GLOBAL, "hdr", 0);
		}

		/* tabs */
		for (int i = 0; i < kTabCount; i++) {
			RECT r = tabRect(i, W);
			int tw = r.right - r.left, th = r.bottom - r.top;
			bool sel = (i == tab_);
			if (!sel && i == hover_)
				p.round(r.left + S(4), r.top + S(2), tw - S(8), th - S(10), S(8), col::card);
			p.text(kTabNames[i], fBody_, sel ? col::text : (i == hover_ ? col::text : col::dim),
				r.left, r.top, tw, th - S(4), DT_CENTER | DT_VCENTER);
			if (sel) p.round(r.left + S(14), r.bottom - S(4), tw - S(28), S(3), S(1), col::accent);
		}
	}

	void addHitRaw(int x, int y, int w, int h, int id, const std::string &arg, int idx) {
		Hit hit;
		hit.r.left = x; hit.r.right = x + w; hit.r.top = y; hit.r.bottom = y + h;
		hit.id = id; hit.arg = arg; hit.idx = idx;
		hits_.push_back(hit);
	}

	void drawFooter(Painter &p, int W, int H) {
		int fh = footerH();
		p.rect(0, H - fh, W, fh, col::header);
		p.rect(0, H - fh, W, 1, col::line);
		p.text(fmt("VK-XPU 2.0   |   Overlay %s   |   Ctrl+Alt+O toggles the overlay from any application   |   Left/Right arrows switch tabs",
				cfg_.globalOn ? "ON" : "OFF"),
			fSmall_, col::dim, margin(), H - fh, W - 2 * margin(), fh, DT_LEFT | DT_VCENTER);
	}

	void drawScrollThumb(Painter &p, int W, int H) {
		int vh = viewHeight();
		if (total_ <= vh) return;
		int trackTop = headerBottom() + S(8);
		int trackH = vh - S(16);
		int thumbH = std::max(S(30), trackH * vh / total_);
		int maxScroll = total_ - vh;
		int thumbY = trackTop + (trackH - thumbH) * scroll_ / std::max(1, maxScroll);
		(void)H;
		p.round(W - S(10), thumbY, S(4), thumbH, S(2), col::track);
	}

	HWND hwnd_;
	HINSTANCE hInst_;
	int dpi_;
	int tab_, hover_;
	int scroll_, total_;
	bool tracking_;
	HFONT fTitle_, fHero_, fBody_, fSmall_, fSection_, fBig_;
	HICON iconBig_, iconSmall_, iconOverlay_;
	Items items_;
	std::vector<int> heights_;
	InfoProvider info_;

	vk::OverlaySettings cfg_;
	Overlay ov_;
	Bench bench_;
	std::vector<Hit> hits_;
	bool dragging_;
	Hit dragHit_;
	int hoverId_, hoverIdx_;
	std::string hoverArg_;
	std::vector<RunningApp> apps_;
	std::vector<std::string> listedApps_;
	DWORD appsTick_;
	UINT taskbarMsg_;
	bool exiting_;
	bool hotkeyOk_[4];
	std::string aboutMsg_;
	int curTop_, curBottom_;
};

} // namespace

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE, LPSTR, int) {
	/* no "insert disk" popups when probing drives */
	SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);

	/* Crisp rendering on high-DPI screens */
	HMODULE u32 = GetModuleHandleA("user32.dll");
	if (u32) {
		typedef BOOL(WINAPI * DpiFn)(void);
		DpiFn f = reinterpret_cast<DpiFn>(reinterpret_cast<void *>(GetProcAddress(u32, "SetProcessDPIAware")));
		if (f) f();
	}

	/* single instance: a second launch brings the first one to the front.
	   (An elevated restart waits here until the old instance has exited.) */
	HANDLE mutex = CreateMutexA(NULL, TRUE, "VK-XPU-SingleInstance");
	bool already = (mutex == NULL) || GetLastError() == ERROR_ALREADY_EXISTS;
	if (already) {
		bool owned = false;
		if (mutex) {
			DWORD r = WaitForSingleObject(mutex, 6000);
			owned = (r == WAIT_OBJECT_0 || r == WAIT_ABANDONED);
		}
		if (!owned) {
			HWND other = FindWindowA("VKXPUWindowClass", NULL);
			if (other) PostMessageA(other, WM_APP + 2, 0, 0);
			if (mutex) CloseHandle(mutex);
			return 0;
		}
	}

	int code = 0;
	{
		MainWindow win;
		if (win.create(hInstance)) {
			MSG msg;
			while (GetMessageA(&msg, NULL, 0, 0) > 0) {
				TranslateMessage(&msg);
				DispatchMessageA(&msg);
			}
			code = static_cast<int>(msg.wParam);
		}
	}
	if (mutex) { ReleaseMutex(mutex); CloseHandle(mutex); }
	return code;
}
