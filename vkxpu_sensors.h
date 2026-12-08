/*
 * VK-XPU sensors - live hardware readings used by the overlay.
 *
 * This header is included by main.cpp INSIDE its anonymous namespace, after
 * the helper functions (fmt, trim, regStr, regU64), CpuLoad, Topology and
 * XProcessorPowerInfo have been defined.
 *
 * Sources (all loaded dynamically, nothing here can break the build/link):
 *   CPU load / RAM ........ GetSystemTimes, NtQuerySystemInformation, GlobalMemoryStatusEx
 *   CPU clock ............. CallNtPowerInformation (powrprof.dll)
 *   CPU temperature ....... PDH "Thermal Zone Information" (ACPI thermal zones; not on every PC)
 *   NVIDIA GPU ............ nvml.dll (shipped with the NVIDIA driver): load, temp, clock, fan, VRAM, power
 *   Any other GPU ......... PDH "GPU Engine" / "GPU Adapter Memory" counters (load + VRAM only)
 *   FPS ................... ETW (Microsoft-Windows-DXGI / D3D9 Present events). Needs administrator.
 *
 * A value that cannot be read is reported as -1 and the overlay hides that row.
 */
#ifndef VKXPU_SENSORS_H
#define VKXPU_SENSORS_H

#ifndef PROCESS_QUERY_LIMITED_INFORMATION
#define PROCESS_QUERY_LIMITED_INFORMATION 0x1000
#endif

std::string exeOfPid(DWORD pid) {
	if (!pid) return "";
	HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (!h) return "";
	char buf[1024];
	DWORD n = sizeof(buf);
	std::string r;
	if (QueryFullProcessImageNameA(h, 0, buf, &n)) r = vk::baseName(std::string(buf, n));
	CloseHandle(h);
	return r;
}

/* ---------------------------------------------------------------- */
/* PDH (loaded dynamically, own struct definitions)                  */
/* ---------------------------------------------------------------- */

struct alignas(8) XPdhValue {
	DWORD status;
	DWORD pad;
	double d;
};
struct XPdhItem {
	LPSTR name;
	XPdhValue v;
};

class Pdh {
public:
	Pdh() : mod_(NULL), q_(NULL), cEng_(NULL), cMem_(NULL), cTemp_(NULL),
	        open_(NULL), add_(NULL), collect_(NULL), getArr_(NULL), close_(NULL) {}
	~Pdh() {
		if (q_ && close_) close_(q_);
		if (mod_) FreeLibrary(mod_);
	}

	bool init() {
		mod_ = LoadLibraryA("pdh.dll");
		if (!mod_) return false;
		open_ = reinterpret_cast<OpenFn>(reinterpret_cast<void *>(GetProcAddress(mod_, "PdhOpenQueryA")));
		add_ = reinterpret_cast<AddFn>(reinterpret_cast<void *>(GetProcAddress(mod_, "PdhAddEnglishCounterA")));
		collect_ = reinterpret_cast<CollectFn>(reinterpret_cast<void *>(GetProcAddress(mod_, "PdhCollectQueryData")));
		getArr_ = reinterpret_cast<GetArrFn>(reinterpret_cast<void *>(GetProcAddress(mod_, "PdhGetFormattedCounterArrayA")));
		close_ = reinterpret_cast<CloseFn>(reinterpret_cast<void *>(GetProcAddress(mod_, "PdhCloseQuery")));
		if (!open_ || !add_ || !collect_ || !getArr_ || !close_) return false;
		if (open_(NULL, 0, &q_) != 0) { q_ = NULL; return false; }
		add_(q_, "\\GPU Engine(*)\\Utilization Percentage", 0, &cEng_);
		add_(q_, "\\GPU Adapter Memory(*)\\Dedicated Usage", 0, &cMem_);
		add_(q_, "\\Thermal Zone Information(*)\\Temperature", 0, &cTemp_);
		collect_(q_); /* rate counters need a first sample */
		return true;
	}

	void collect() { if (q_) collect_(q_); }
	bool hasGpuEngine() const { return cEng_ != NULL; }
	bool hasGpuMemory() const { return cMem_ != NULL; }
	bool hasTemp() const { return cTemp_ != NULL; }

	/* GPU load in %: for every adapter take the busiest engine type (3D, Compute, Copy, ...), then the busiest adapter. */
	double gpuLoad() {
		std::vector<std::pair<std::string, double> > v;
		if (!fetch(cEng_, v)) return -1.0;
		std::map<std::string, double> sums; /* "adapter|engtype" -> summed utilisation */
		for (size_t i = 0; i < v.size(); i++) {
			const std::string &n = v[i].first;
			size_t luid = n.find("luid_");
			size_t eng = n.find("_eng_");
			size_t typ = n.find("engtype_");
			if (luid == std::string::npos || typ == std::string::npos) continue;
			std::string adapter = n.substr(luid, eng == std::string::npos || eng < luid ? std::string::npos : eng - luid);
			sums[adapter + "|" + n.substr(typ)] += v[i].second;
		}
		double best = 0.0;
		for (std::map<std::string, double>::iterator it = sums.begin(); it != sums.end(); ++it)
			best = std::max(best, it->second);
		return std::min(100.0, best);
	}

	/* dedicated VRAM in use (bytes), busiest adapter */
	double vramUsed() {
		std::vector<std::pair<std::string, double> > v;
		if (!fetch(cMem_, v) || v.empty()) return -1.0;
		double best = 0.0;
		for (size_t i = 0; i < v.size(); i++) best = std::max(best, v[i].second);
		return best;
	}

	/* hottest ACPI thermal zone in degrees C, or -1 */
	double thermal() {
		std::vector<std::pair<std::string, double> > v;
		if (!fetch(cTemp_, v)) return -1.0;
		double best = -1.0;
		for (size_t i = 0; i < v.size(); i++) {
			double c = v[i].second - 273.15; /* counter is in Kelvin */
			if (c > 15.0 && c < 125.0) best = std::max(best, c);
		}
		return best;
	}

private:
	typedef LONG(WINAPI *OpenFn)(LPCSTR, DWORD_PTR, HANDLE *);
	typedef LONG(WINAPI *AddFn)(HANDLE, LPCSTR, DWORD_PTR, HANDLE *);
	typedef LONG(WINAPI *CollectFn)(HANDLE);
	typedef LONG(WINAPI *GetArrFn)(HANDLE, DWORD, LPDWORD, LPDWORD, XPdhItem *);
	typedef LONG(WINAPI *CloseFn)(HANDLE);

	bool fetch(HANDLE c, std::vector<std::pair<std::string, double> > &out) {
		out.clear();
		if (!c || !getArr_) return false;
		DWORD sz = 0, cnt = 0;
		LONG st = getArr_(c, 0x200 /* PDH_FMT_DOUBLE */, &sz, &cnt, NULL);
		if (static_cast<DWORD>(st) != 0x800007D2u /* PDH_MORE_DATA */ || sz == 0) return false;
		std::vector<BYTE> buf(sz + 64);
		XPdhItem *it = reinterpret_cast<XPdhItem *>(&buf[0]);
		st = getArr_(c, 0x200, &sz, &cnt, it);
		if (st != 0) return false;
		for (DWORD i = 0; i < cnt; i++) {
			if (it[i].v.status != 0 && it[i].v.status != 1) continue; /* VALID_DATA / NEW_DATA */
			out.push_back(std::make_pair(std::string(it[i].name ? it[i].name : ""), it[i].v.d));
		}
		return !out.empty();
	}

	HMODULE mod_;
	HANDLE q_, cEng_, cMem_, cTemp_;
	OpenFn open_;
	AddFn add_;
	CollectFn collect_;
	GetArrFn getArr_;
	CloseFn close_;
};

/* ---------------------------------------------------------------- */
/* NVML (NVIDIA driver library)                                      */
/* ---------------------------------------------------------------- */

struct XNvmlUtil { unsigned gpu, memory; };
struct XNvmlMem { unsigned long long total, free, used; };

class Nvml {
public:
	Nvml() : mod_(NULL), dev_(NULL), ok_(false), shut_(NULL), name_(NULL), temp_(NULL), clock_(NULL),
	         fan_(NULL), util_(NULL), mem_(NULL), power_(NULL) {}
	~Nvml() {
		if (ok_ && shut_) shut_();
		if (mod_) FreeLibrary(mod_);
	}

	bool init() {
		mod_ = LoadLibraryA("nvml.dll");
		if (!mod_) mod_ = LoadLibraryA("C:\\Program Files\\NVIDIA Corporation\\NVSMI\\nvml.dll");
		if (!mod_) return false;
		typedef int (*InitFn)(void);
		typedef int (*HandleFn)(unsigned, void **);
		InitFn init = reinterpret_cast<InitFn>(reinterpret_cast<void *>(GetProcAddress(mod_, "nvmlInit_v2")));
		if (!init) init = reinterpret_cast<InitFn>(reinterpret_cast<void *>(GetProcAddress(mod_, "nvmlInit")));
		HandleFn byIndex = reinterpret_cast<HandleFn>(reinterpret_cast<void *>(GetProcAddress(mod_, "nvmlDeviceGetHandleByIndex_v2")));
		if (!byIndex) byIndex = reinterpret_cast<HandleFn>(reinterpret_cast<void *>(GetProcAddress(mod_, "nvmlDeviceGetHandleByIndex")));
		shut_ = reinterpret_cast<ShutFn>(reinterpret_cast<void *>(GetProcAddress(mod_, "nvmlShutdown")));
		name_ = reinterpret_cast<NameFn>(reinterpret_cast<void *>(GetProcAddress(mod_, "nvmlDeviceGetName")));
		temp_ = reinterpret_cast<TempFn>(reinterpret_cast<void *>(GetProcAddress(mod_, "nvmlDeviceGetTemperature")));
		clock_ = reinterpret_cast<ClockFn>(reinterpret_cast<void *>(GetProcAddress(mod_, "nvmlDeviceGetClockInfo")));
		fan_ = reinterpret_cast<FanFn>(reinterpret_cast<void *>(GetProcAddress(mod_, "nvmlDeviceGetFanSpeed")));
		util_ = reinterpret_cast<UtilFn>(reinterpret_cast<void *>(GetProcAddress(mod_, "nvmlDeviceGetUtilizationRates")));
		mem_ = reinterpret_cast<MemFn>(reinterpret_cast<void *>(GetProcAddress(mod_, "nvmlDeviceGetMemoryInfo")));
		power_ = reinterpret_cast<PowerFn>(reinterpret_cast<void *>(GetProcAddress(mod_, "nvmlDeviceGetPowerUsage")));
		if (!init || !byIndex) return false;
		if (init() != 0) return false;
		ok_ = true;
		if (byIndex(0, &dev_) != 0 || !dev_) { ok_ = false; return false; }
		return true;
	}

	bool ok() const { return ok_; }

	std::string name() const {
		char b[96] = {};
		if (ok_ && name_ && name_(dev_, b, sizeof(b) - 1) == 0) return b;
		return "";
	}
	double temperature() const { unsigned v = 0; return ok_ && temp_ && temp_(dev_, 0 /* GPU */, &v) == 0 ? v : -1.0; }
	double clock() const { unsigned v = 0; return ok_ && clock_ && clock_(dev_, 0 /* graphics */, &v) == 0 ? v : -1.0; }
	double fan() const { unsigned v = 0; return ok_ && fan_ && fan_(dev_, &v) == 0 ? v : -1.0; }
	double power() const { unsigned v = 0; return ok_ && power_ && power_(dev_, &v) == 0 ? v / 1000.0 : -1.0; }
	double load() const { XNvmlUtil u = {0, 0}; return ok_ && util_ && util_(dev_, &u) == 0 ? u.gpu : -1.0; }
	bool memory(double &usedBytes, double &totalBytes) const {
		XNvmlMem m = {0, 0, 0};
		if (!ok_ || !mem_ || mem_(dev_, &m) != 0) return false;
		usedBytes = static_cast<double>(m.used);
		totalBytes = static_cast<double>(m.total);
		return true;
	}

private:
	typedef int (*ShutFn)(void);
	typedef int (*NameFn)(void *, char *, unsigned);
	typedef int (*TempFn)(void *, int, unsigned *);
	typedef int (*ClockFn)(void *, int, unsigned *);
	typedef int (*FanFn)(void *, unsigned *);
	typedef int (*UtilFn)(void *, XNvmlUtil *);
	typedef int (*MemFn)(void *, XNvmlMem *);
	typedef int (*PowerFn)(void *, unsigned *);

	HMODULE mod_;
	void *dev_;
	bool ok_;
	ShutFn shut_;
	NameFn name_;
	TempFn temp_;
	ClockFn clock_;
	FanFn fan_;
	UtilFn util_;
	MemFn mem_;
	PowerFn power_;
};

/* ---------------------------------------------------------------- */
/* FPS via ETW (administrator required)                              */
/* ---------------------------------------------------------------- */

bool isElevated() {
	HANDLE tok = NULL;
	bool r = false;
	if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
		TOKEN_ELEVATION e;
		DWORD sz = sizeof(e);
		if (GetTokenInformation(tok, TokenElevation, &e, sizeof(e), &sz)) r = e.TokenIsElevated != 0;
		CloseHandle(tok);
	}
	return r;
}

#ifndef VKXPU_NO_ETW
class FpsMonitor {
public:
	enum State { Stopped, Active, NeedsAdmin, Failed, Unsupported };

	FpsMonitor() : state_(Stopped), session_(0), thread_(NULL), err_(0), freq_(1.0) {
		InitializeCriticalSection(&cs_);
		LARGE_INTEGER f;
		QueryPerformanceFrequency(&f);
		freq_ = f.QuadPart > 0 ? static_cast<double>(f.QuadPart) : 1.0;
	}
	~FpsMonitor() {
		stop();
		DeleteCriticalSection(&cs_);
	}

	State state() const { return state_; }
	unsigned long error() const { return err_; }

	std::string statusText() const {
		switch (state_) {
			case Active:      return "Active - capturing Present() calls of DirectX 9/10/11/12 apps";
			case NeedsAdmin:  return "Needs administrator rights (Windows only allows frame capture for admins)";
			case Unsupported: return "Not available in this build";
			case Failed:      return fmt("Could not start capture (Windows error %lu)", err_);
			default:          return "Stopped";
		}
	}

	bool start() {
		if (state_ == Active) return true;
		if (!isElevated()) { state_ = NeedsAdmin; return false; }

		std::vector<BYTE> props;
		fillProps(props);
		/* remove a stale session left by a crashed run */
		ControlTraceA(0, kSession, reinterpret_cast<EVENT_TRACE_PROPERTIES *>(&props[0]), EVENT_TRACE_CONTROL_STOP);
		fillProps(props);
		TRACEHANDLE h = 0;
		ULONG r = StartTraceA(&h, kSession, reinterpret_cast<EVENT_TRACE_PROPERTIES *>(&props[0]));
		if (r != ERROR_SUCCESS) {
			err_ = r;
			state_ = (r == ERROR_ACCESS_DENIED) ? NeedsAdmin : Failed;
			return false;
		}
		session_ = h;

		typedef ULONG(WINAPI * EnableFn)(TRACEHANDLE, const GUID *, ULONG, UCHAR, ULONGLONG, ULONGLONG, ULONG, void *);
		HMODULE adv = GetModuleHandleA("advapi32.dll");
		EnableFn en = adv ? reinterpret_cast<EnableFn>(reinterpret_cast<void *>(GetProcAddress(adv, "EnableTraceEx2"))) : NULL;
		if (!en) { shutdownSession(); state_ = Unsupported; return false; }
		const GUID *guids[2] = {&kDxgi, &kD3d9};
		for (int i = 0; i < 2; i++) {
			ULONG e = en(session_, guids[i], 1 /* EVENT_CONTROL_CODE_ENABLE_PROVIDER */, 4 /* TRACE_LEVEL_INFORMATION */,
				0, 0, 0, NULL);
			if (e != ERROR_SUCCESS) { err_ = e; shutdownSession(); state_ = Failed; return false; }
		}

		g_self = this;
		thread_ = CreateThread(NULL, 0, &FpsMonitor::threadMain, this, 0, NULL);
		if (!thread_) { err_ = GetLastError(); shutdownSession(); g_self = NULL; state_ = Failed; return false; }
		state_ = Active;
		return true;
	}

	void stop() {
		if (state_ != Active && !thread_) return;
		shutdownSession();
		if (thread_) {
			WaitForSingleObject(thread_, 3000);
			CloseHandle(thread_);
			thread_ = NULL;
		}
		g_self = NULL;
		state_ = Stopped;
	}

	/* fps of one process; false when it has not presented recently */
	bool get(DWORD pid, double &fps, double &frameMs) {
		if (state_ != Active) return false;
		LARGE_INTEGER n;
		QueryPerformanceCounter(&n);
		double now = static_cast<double>(n.QuadPart) / freq_;
		EnterCriticalSection(&cs_);
		bool ok = calc_.query(pid, now, fps, frameMs);
		LeaveCriticalSection(&cs_);
		return ok;
	}

	std::vector<unsigned> pids() {
		EnterCriticalSection(&cs_);
		std::vector<unsigned> v = calc_.pids();
		LeaveCriticalSection(&cs_);
		return v;
	}

	/* 1 = DXGI (D3D10/11/12), 2 = D3D9, 0 = unknown */
	int provider(unsigned pid) {
		EnterCriticalSection(&cs_);
		std::map<unsigned, int>::iterator it = prov_.find(pid);
		int p = it == prov_.end() ? 0 : it->second;
		LeaveCriticalSection(&cs_);
		return p;
	}

	void housekeeping() {
		if (state_ != Active) return;
		LARGE_INTEGER n;
		QueryPerformanceCounter(&n);
		EnterCriticalSection(&cs_);
		double now = static_cast<double>(n.QuadPart) / freq_;
		calc_.prune(now);
		for (std::map<unsigned, int>::iterator it = prov_.begin(); it != prov_.end();) {
			double f, m;
			if (!calc_.query(it->first, now, f, m, 10.0)) prov_.erase(it++);
			else ++it;
		}
		LeaveCriticalSection(&cs_);
	}

private:
	static const char *const kSession;
	static const GUID kDxgi;
	static const GUID kD3d9;
	static FpsMonitor *g_self;

	static void fillProps(std::vector<BYTE> &b) {
		size_t len = strlen(kSession) + 1;
		b.assign(sizeof(EVENT_TRACE_PROPERTIES) + len + 8, 0);
		EVENT_TRACE_PROPERTIES *p = reinterpret_cast<EVENT_TRACE_PROPERTIES *>(&b[0]);
		p->Wnode.BufferSize = static_cast<ULONG>(b.size());
		p->Wnode.Flags = WNODE_FLAG_TRACED_GUID;
		p->Wnode.ClientContext = 1; /* QueryPerformanceCounter timestamps */
		p->LogFileMode = EVENT_TRACE_REAL_TIME_MODE;
		p->FlushTimer = 1;
		p->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
		memcpy(&b[sizeof(EVENT_TRACE_PROPERTIES)], kSession, len);
	}

	void shutdownSession() {
		if (!session_) return;
		std::vector<BYTE> props;
		fillProps(props);
		ControlTraceA(session_, NULL, reinterpret_cast<EVENT_TRACE_PROPERTIES *>(&props[0]), EVENT_TRACE_CONTROL_STOP);
		session_ = 0;
	}

	static DWORD WINAPI threadMain(LPVOID) {
		EVENT_TRACE_LOGFILEA lf;
		memset(&lf, 0, sizeof(lf));
		lf.LoggerName = const_cast<LPSTR>(kSession);
		lf.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD;
		lf.EventRecordCallback = &FpsMonitor::onEvent;
		TRACEHANDLE h = OpenTraceA(&lf);
		if (h == INVALID_PROCESSTRACE_HANDLE) return 1;
		ProcessTrace(&h, 1, NULL, NULL); /* blocks until the session is stopped */
		CloseTrace(h);
		return 0;
	}

	static VOID WINAPI onEvent(PEVENT_RECORD r) {
		FpsMonitor *m = g_self;
		if (!m || !r) return;
		int prov = 0;
		USHORT id = r->EventHeader.EventDescriptor.Id;
		if (id == 42 && memcmp(&r->EventHeader.ProviderId, &kDxgi, sizeof(GUID)) == 0) prov = 1;      /* DXGI Present_Start */
		else if (id == 1 && memcmp(&r->EventHeader.ProviderId, &kD3d9, sizeof(GUID)) == 0) prov = 2;  /* D3D9 Present_Start */
		if (!prov) return;
		m->onPresent(r->EventHeader.ProcessId, prov, static_cast<double>(r->EventHeader.TimeStamp.QuadPart) / m->freq_);
	}

	void onPresent(unsigned pid, int provider, double t) {
		EnterCriticalSection(&cs_);
		std::map<unsigned, int>::iterator it = prov_.find(pid);
		if (it == prov_.end()) prov_[pid] = provider;       /* first API seen for a process wins, avoids double counting */
		if (prov_[pid] == provider) calc_.add(pid, t);
		LeaveCriticalSection(&cs_);
	}

	volatile State state_;
	TRACEHANDLE session_;
	HANDLE thread_;
	unsigned long err_;
	double freq_;
	CRITICAL_SECTION cs_;
	vk::FpsCalc calc_;
	std::map<unsigned, int> prov_;
};

const char *const FpsMonitor::kSession = "VK-XPU-FPS";
/* Microsoft-Windows-DXGI  {CA11C036-0102-4A2D-A6AD-F03CFED5D3C9} */
const GUID FpsMonitor::kDxgi = {0xCA11C036, 0x0102, 0x4A2D, {0xA6, 0xAD, 0xF0, 0x3C, 0xFE, 0xD5, 0xD3, 0xC9}};
/* Microsoft-Windows-D3D9  {783ACA0A-790E-4D7F-8451-AA850511C6B9} */
const GUID FpsMonitor::kD3d9 = {0x783ACA0A, 0x790E, 0x4D7F, {0x84, 0x51, 0xAA, 0x85, 0x05, 0x11, 0xC6, 0xB9}};
FpsMonitor *FpsMonitor::g_self = NULL;

#else /* VKXPU_NO_ETW: FPS capture compiled out */
class FpsMonitor {
public:
	enum State { Stopped, Active, NeedsAdmin, Failed, Unsupported };
	State state() const { return Unsupported; }
	unsigned long error() const { return 0; }
	std::string statusText() const { return "Not available in this build"; }
	bool start() { return false; }
	void stop() {}
	bool get(DWORD, double &, double &) { return false; }
	std::vector<unsigned> pids() { return std::vector<unsigned>(); }
	int provider(unsigned) { return 0; }
	void housekeeping() {}
};
#endif

/* ---------------------------------------------------------------- */
/* Snapshot + Sensors                                                */
/* ---------------------------------------------------------------- */

struct Snapshot {
	std::string cpuName, gpuName;
	double cpuLoad, cpuClockMHz, cpuTemp;
	double ramUsedGB, ramTotalGB, ramPct;
	double gpuLoad, gpuTemp, gpuClockMHz, gpuFan, gpuPower, vramUsedGB, vramTotalGB;
	double fps, frameMs;
	std::string fpsApi;
	Snapshot()
		: cpuLoad(0), cpuClockMHz(-1), cpuTemp(-1), ramUsedGB(0), ramTotalGB(0), ramPct(0),
		  gpuLoad(-1), gpuTemp(-1), gpuClockMHz(-1), gpuFan(-1), gpuPower(-1), vramUsedGB(-1), vramTotalGB(-1),
		  fps(-1), frameMs(-1) {}
};

class Sensors {
public:
	Sensors() : fpsPid_(0), vramRegGB_(0.0), callNt_(NULL) {
		snap_.cpuName = cpuBrand();
		pdh_.init();
		nvml_.init();
		if (nvml_.ok()) snap_.gpuName = nvml_.name();
		pickRegistryGpu();
		if (snap_.gpuName.empty()) snap_.gpuName = regGpuName_;
		HMODULE mod = LoadLibraryA("powrprof.dll");
		if (mod) callNt_ = reinterpret_cast<CallNtFn>(reinterpret_cast<void *>(GetProcAddress(mod, "CallNtPowerInformation")));
		update(); /* primes delta counters */
	}

	const Snapshot &snap() const { return snap_; }
	FpsMonitor &fps() { return fps_; }
	const std::vector<double> &fpsHistory() const { return hist_; }
	bool nvidia() const { return nvml_.ok(); }
	bool hasGpuCounters() const { return pdh_.hasGpuEngine(); }

	/* process whose frame rate should be reported (foreground application) */
	void setFpsTarget(DWORD pid, const std::string &exe) { fpsPid_ = pid; fpsExe_ = exe; }

	void update() {
		Snapshot &s = snap_;
		/* CPU */
		s.cpuLoad = load_.sample();
		s.cpuClockMHz = readCpuClock();

		/* RAM */
		MEMORYSTATUSEX ms;
		memset(&ms, 0, sizeof(ms));
		ms.dwLength = sizeof(ms);
		if (GlobalMemoryStatusEx(&ms)) {
			const double gb = 1024.0 * 1024.0 * 1024.0;
			s.ramTotalGB = ms.ullTotalPhys / gb;
			s.ramUsedGB = (ms.ullTotalPhys - ms.ullAvailPhys) / gb;
			s.ramPct = ms.dwMemoryLoad;
		}

		/* PDH-based (CPU temp, generic GPU) */
		pdh_.collect();
		s.cpuTemp = pdh_.hasTemp() ? pdh_.thermal() : -1.0;

		/* GPU */
		const double gb = 1024.0 * 1024.0 * 1024.0;
		if (nvml_.ok()) {
			s.gpuLoad = nvml_.load();
			s.gpuTemp = nvml_.temperature();
			s.gpuClockMHz = nvml_.clock();
			s.gpuFan = nvml_.fan();
			s.gpuPower = nvml_.power();
			double used = 0, total = 0;
			if (nvml_.memory(used, total)) { s.vramUsedGB = used / gb; s.vramTotalGB = total / gb; }
		} else {
			s.gpuLoad = pdh_.hasGpuEngine() ? pdh_.gpuLoad() : -1.0;
			s.gpuTemp = s.gpuClockMHz = s.gpuFan = s.gpuPower = -1.0;
			double u = pdh_.hasGpuMemory() ? pdh_.vramUsed() : -1.0;
			s.vramUsedGB = u >= 0 ? u / gb : -1.0;
			s.vramTotalGB = vramRegGB_ > 0 ? vramRegGB_ : -1.0;
		}

		/* FPS of the foreground application */
		s.fps = s.frameMs = -1.0;
		s.fpsApi.clear();
		if (fps_.state() == FpsMonitor::Active && fpsPid_) {
			double f = 0, m = 0;
			DWORD used = fpsPid_;
			bool ok = fps_.get(fpsPid_, f, m);
			if (!ok && !fpsExe_.empty()) { /* e.g. browsers: the GPU process presents, same exe name as the window owner */
				std::vector<unsigned> ps = fps_.pids();
				double best = -1.0;
				for (size_t i = 0; i < ps.size(); i++) {
					if (ps[i] == fpsPid_) continue;
					std::map<DWORD, std::string>::iterator ce = exeCache_.find(ps[i]);
					if (ce == exeCache_.end()) ce = exeCache_.insert(std::make_pair(static_cast<DWORD>(ps[i]), exeOfPid(ps[i]))).first;
					if (ce->second.empty() || !vk::iequals(ce->second, fpsExe_)) continue;
					double ff = 0, mm = 0;
					if (fps_.get(ps[i], ff, mm) && ff > best) { best = ff; f = ff; m = mm; used = ps[i]; ok = true; }
				}
			}
			if (ok) {
				s.fps = f; s.frameMs = m;
				int pv = fps_.provider(used);
				s.fpsApi = pv == 1 ? "DXGI" : (pv == 2 ? "D3D9" : "");
			}
			if (exeCache_.size() > 256) exeCache_.clear();
		}
		hist_.push_back(s.fps > 0 ? s.fps : 0.0);
		if (hist_.size() > 90) hist_.erase(hist_.begin());
		if (++housekeepTick_ % 20 == 0) fps_.housekeeping();
	}

private:
	typedef LONG(WINAPI * CallNtFn)(int, PVOID, ULONG, PVOID, ULONG);

	static std::string cpuBrand() {
		CpuId id;
		return id.brand();
	}

	double readCpuClock() {
		if (!callNt_) return -1.0;
		int n = Topology::threads();
		if (n <= 0) return -1.0;
		std::vector<XProcessorPowerInfo> ppi(n);
		if (callNt_(kProcessorInformationLevel, NULL, 0, &ppi[0], static_cast<ULONG>(ppi.size() * sizeof(ppi[0]))) != 0) return -1.0;
		ULONG best = 0;
		for (int i = 0; i < n; i++) best = std::max(best, ppi[i].CurrentMhz);
		return best ? static_cast<double>(best) : -1.0;
	}

	void pickRegistryGpu() {
		const char *base = "SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}\\";
		ULONGLONG bestMem = 0;
		bool first = true;
		for (int i = 0; i < 32; i++) {
			std::string path = std::string(base) + fmt("%04d", i);
			std::string desc = regStr(HKEY_LOCAL_MACHINE, path.c_str(), "DriverDesc");
			if (desc.empty()) continue;
			ULONGLONG mem = 0;
			if (!regU64(HKEY_LOCAL_MACHINE, path.c_str(), "HardwareInformation.qwMemorySize", mem))
				regU64(HKEY_LOCAL_MACHINE, path.c_str(), "HardwareInformation.MemorySize", mem);
			if (first || mem > bestMem) { regGpuName_ = desc; bestMem = mem; first = false; }
		}
		vramRegGB_ = static_cast<double>(bestMem) / (1024.0 * 1024.0 * 1024.0);
	}

	Snapshot snap_;
	CpuLoad load_;
	Pdh pdh_;
	Nvml nvml_;
	FpsMonitor fps_;
	std::vector<double> hist_;
	DWORD fpsPid_;
	std::string fpsExe_;
	std::map<DWORD, std::string> exeCache_;
	std::string regGpuName_;
	double vramRegGB_;
	CallNtFn callNt_;
	unsigned housekeepTick_ = 0;
};

#endif
