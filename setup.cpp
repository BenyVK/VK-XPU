/*
 * VK-XPU Setup - self-contained installer / uninstaller (pure Win32).
 *
 * build.bat embeds the freshly built VK-XPU.exe into this program as a resource (setup.rc, id 100),
 * so the resulting Setup.exe is ONE file that needs nothing else.
 *
 *   Setup.exe                 interactive install
 *   Setup.exe /S              silent install (desktop shortcut, no autostart)
 *   Setup.exe /S /AUTOSTART   silent install + start with Windows
 *   Uninstall.exe /uninstall  (a copy of this program is placed in the install folder)
 */
#define _WIN32_WINNT 0x0601
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>

#include <string>
#include <ctype.h>
#include <stdlib.h>

namespace {

const char *kName = "VK-XPU";
const char *kVersion = "2.0";
const char *kExe = "VK-XPU.exe";
const char *kUninstallKey = "Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\VK-XPU";

std::string folder(int csidl) {
	char p[MAX_PATH] = {};
	if (FAILED(SHGetFolderPathA(NULL, csidl, NULL, 0, p))) return "";
	return p;
}

/* run a command line hidden and wait for it */
bool run(const std::string &cmd, DWORD waitMs = 20000) {
	STARTUPINFOA si;
	PROCESS_INFORMATION pi;
	memset(&si, 0, sizeof(si));
	memset(&pi, 0, sizeof(pi));
	si.cb = sizeof(si);
	si.dwFlags = STARTF_USESHOWWINDOW;
	si.wShowWindow = SW_HIDE;
	std::string c = cmd; /* CreateProcess may modify the buffer */
	if (!CreateProcessA(NULL, &c[0], NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) return false;
	WaitForSingleObject(pi.hProcess, waitMs);
	DWORD code = 1;
	GetExitCodeProcess(pi.hProcess, &code);
	CloseHandle(pi.hProcess);
	CloseHandle(pi.hThread);
	return code == 0;
}

std::string psq(const std::string &s) { /* PowerShell single-quote escape */
	std::string o;
	for (size_t i = 0; i < s.size(); i++) { if (s[i] == '\'') o += '\''; o += s[i]; }
	return o;
}

bool makeShortcut(const std::string &lnk, const std::string &target, const std::string &dir) {
	std::string ps = "powershell.exe -NoProfile -ExecutionPolicy Bypass -Command \"$s=(New-Object -ComObject WScript.Shell).CreateShortcut('" +
		psq(lnk) + "');$s.TargetPath='" + psq(target) + "';$s.WorkingDirectory='" + psq(dir) + "';$s.IconLocation='" +
		psq(target) + ",0';$s.Description='VK-XPU';$s.Save()\"";
	return run(ps);
}

bool writeResourceExe(const std::string &dest) {
	HRSRC r = FindResourceA(NULL, MAKEINTRESOURCEA(100), MAKEINTRESOURCEA(10) /* RT_RCDATA */);
	if (!r) return false;
	HGLOBAL g = LoadResource(NULL, r);
	DWORD sz = SizeofResource(NULL, r);
	const void *data = g ? LockResource(g) : NULL;
	if (!data || !sz) return false;
	HANDLE f = CreateFileA(dest.c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE) return false;
	DWORD w = 0;
	bool ok = WriteFile(f, data, sz, &w, NULL) && w == sz;
	CloseHandle(f);
	return ok;
}

void killApp() {
	run(std::string("taskkill.exe /F /IM ") + kExe, 8000);
	Sleep(600);
}

void regSet(HKEY k, const char *name, const std::string &v) {
	RegSetValueExA(k, name, 0, REG_SZ, reinterpret_cast<const BYTE *>(v.c_str()), static_cast<DWORD>(v.size() + 1));
}

std::string installDir() { return folder(CSIDL_PROGRAM_FILES) + "\\" + kName; }
std::string startMenuLnk() { return folder(CSIDL_COMMON_PROGRAMS) + "\\" + kName + ".lnk"; }
std::string desktopLnk() { return folder(CSIDL_COMMON_DESKTOPDIRECTORY) + "\\" + kName + ".lnk"; }

bool has(const std::string &cmdline, const char *flag) {
	std::string a = cmdline, b = flag;
	for (size_t i = 0; i < a.size(); i++) a[i] = static_cast<char>(tolower(static_cast<unsigned char>(a[i])));
	for (size_t i = 0; i < b.size(); i++) b[i] = static_cast<char>(tolower(static_cast<unsigned char>(b[i])));
	return a.find(b) != std::string::npos;
}

int doInstall(bool silent, bool autostartFlag) {
	std::string dir = installDir();
	if (!silent) {
		std::string q = std::string("Install ") + kName + " " + kVersion + " to:\n\n" + dir + "\n\nContinue?";
		if (MessageBoxA(NULL, q.c_str(), "VK-XPU Setup", MB_YESNO | MB_ICONQUESTION) != IDYES) return 0;
	}
	bool desktop = true, autostart = autostartFlag;
	if (!silent) {
		desktop = MessageBoxA(NULL, "Create a desktop shortcut?", "VK-XPU Setup", MB_YESNO | MB_ICONQUESTION) == IDYES;
		autostart = MessageBoxA(NULL,
			"Start VK-XPU automatically when you sign in to Windows?\n\n"
			"The overlay is then ready in every game (no UAC prompt at sign-in).",
			"VK-XPU Setup", MB_YESNO | MB_ICONQUESTION) == IDYES;
	}

	killApp(); /* an old running copy would block overwriting the file */
	CreateDirectoryA(dir.c_str(), NULL);
	std::string exe = dir + "\\" + kExe;
	if (!writeResourceExe(exe)) {
		MessageBoxA(NULL, "Could not write the program files.\nRun Setup as administrator and close VK-XPU.", "VK-XPU Setup", MB_ICONERROR | MB_OK);
		return 1;
	}

	/* the uninstaller is a copy of this program */
	char self[MAX_PATH * 2];
	GetModuleFileNameA(NULL, self, sizeof(self));
	std::string unin = dir + "\\Uninstall.exe";
	CopyFileA(self, unin.c_str(), FALSE);

	makeShortcut(startMenuLnk(), exe, dir);
	if (desktop) makeShortcut(desktopLnk(), exe, dir);
	if (autostart)
		run(std::string("schtasks.exe /Create /F /TN \"") + kName + "\" /TR \"\\\"" + exe + "\\\"\" /SC ONLOGON /RL HIGHEST");

	/* "Apps & features" entry */
	HKEY k;
	if (RegCreateKeyExA(HKEY_LOCAL_MACHINE, kUninstallKey, 0, NULL, 0, KEY_WRITE | KEY_WOW64_64KEY, NULL, &k, NULL) == ERROR_SUCCESS) {
		regSet(k, "DisplayName", kName);
		regSet(k, "DisplayVersion", kVersion);
		regSet(k, "Publisher", kName);
		regSet(k, "InstallLocation", dir);
		regSet(k, "DisplayIcon", exe);
		regSet(k, "UninstallString", "\"" + unin + "\" /uninstall");
		DWORD one = 1;
		RegSetValueExA(k, "NoModify", 0, REG_DWORD, reinterpret_cast<const BYTE *>(&one), sizeof(one));
		RegSetValueExA(k, "NoRepair", 0, REG_DWORD, reinterpret_cast<const BYTE *>(&one), sizeof(one));
		RegCloseKey(k);
	}

	if (!silent) MessageBoxA(NULL, "VK-XPU was installed.\n\nIt will start now. Ctrl+Alt+O switches the overlay on/off in any application.",
		"VK-XPU Setup", MB_ICONINFORMATION | MB_OK);
	ShellExecuteA(NULL, "open", exe.c_str(), NULL, dir.c_str(), SW_SHOWNORMAL);
	return 0;
}

int doUninstall(bool silent) {
	if (!silent && MessageBoxA(NULL, "Remove VK-XPU from this computer?", "VK-XPU Uninstall", MB_YESNO | MB_ICONQUESTION) != IDYES) return 0;
	std::string dir = installDir();
	killApp();
	run(std::string("schtasks.exe /Delete /F /TN \"") + kName + "\"");
	DeleteFileA(startMenuLnk().c_str());
	DeleteFileA(desktopLnk().c_str());
	DeleteFileA((dir + "\\" + kExe).c_str());
	RegDeleteKeyExA(HKEY_LOCAL_MACHINE, kUninstallKey, KEY_WOW64_64KEY, 0);

	if (!silent && MessageBoxA(NULL, "Also delete your VK-XPU settings (overlay layout, per-application choices)?",
			"VK-XPU Uninstall", MB_YESNO | MB_DEFBUTTON2 | MB_ICONQUESTION) == IDYES) {
		const char *a = getenv("APPDATA");
		if (a && *a) {
			std::string d = std::string(a) + "\\VK-XPU";
			DeleteFileA((d + "\\settings.ini").c_str());
			RemoveDirectoryA(d.c_str());
		}
	}

	/* this program lives in the folder it must delete: let a hidden cmd remove it after we exit */
	std::string cmd = "cmd.exe /c ping 127.0.0.1 -n 3 >nul & del /f /q \"" + dir + "\\Uninstall.exe\" & rmdir \"" + dir + "\"";
	STARTUPINFOA si;
	PROCESS_INFORMATION pi;
	memset(&si, 0, sizeof(si));
	memset(&pi, 0, sizeof(pi));
	si.cb = sizeof(si);
	si.dwFlags = STARTF_USESHOWWINDOW;
	si.wShowWindow = SW_HIDE;
	if (CreateProcessA(NULL, &cmd[0], NULL, NULL, FALSE, CREATE_NO_WINDOW | DETACHED_PROCESS, NULL, NULL, &si, &pi)) {
		CloseHandle(pi.hProcess);
		CloseHandle(pi.hThread);
	}
	if (!silent) MessageBoxA(NULL, "VK-XPU was removed.", "VK-XPU Uninstall", MB_ICONINFORMATION | MB_OK);
	return 0;
}

} // namespace

int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR cmd, int) {
	std::string args = cmd ? cmd : "";
	bool silent = has(args, "/s");
	if (has(args, "/uninstall")) return doUninstall(silent);
	return doInstall(silent, has(args, "/autostart"));
}
