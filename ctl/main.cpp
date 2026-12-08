// Standalone CLI installer and controller for vdisplay-idd (UMDF2 + IddCx).
#define NOMINMAX
#include <windows.h>
#include <cfgmgr32.h>
#include <initguid.h>
#include <newdev.h>
#include <setupapi.h>
#include <winioctl.h>

#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <string>
#include <vector>

#include "../driver/VDisplayIddIoctl.h"

#pragma comment(lib, "cfgmgr32.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "newdev.lib")

namespace {

// Display device class GUID: {4d36e968-e325-11ce-bfc1-08002be10318}
static const GUID kDisplayClassGuid = {
    0x4d36e968, 0xe325, 0x11ce,
    { 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18 }
};

HANDLE g_StopEvent = nullptr;

BOOL WINAPI ConsoleCtrlHandler(DWORD ctrlType) {
    switch (ctrlType) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_LOGOFF_EVENT:
    case CTRL_SHUTDOWN_EVENT:
        if (g_StopEvent) {
            SetEvent(g_StopEvent);
        }
        return TRUE;
    default:
        return FALSE;
    }
}

void PrintUsage() {
    std::fprintf(
        stderr,
        "Usage:\n"
        "  iddctl install [path\\to\\VDisplayIdd.inf]\n"
        "  iddctl uninstall\n"
        "  iddctl status\n"
        "  iddctl set <width> <height> [refresh_hz] [--replug]\n"
        "  iddctl hold <width> <height> [refresh_hz] [--replug]\n"
        "  iddctl unplug\n");
}

bool FindDeviceInterface(std::wstring& outPath) {
    ULONG len = 0;
    CONFIGRET cr = CM_Get_Device_Interface_List_SizeW(
        &len,
        const_cast<LPGUID>(&GUID_DEVINTERFACE_VDISPLAY_IDD),
        nullptr,
        CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
    if (cr != CR_SUCCESS || len <= 1) return false;

    std::vector<wchar_t> buf(len, L'\0');
    cr = CM_Get_Device_Interface_ListW(
        const_cast<LPGUID>(&GUID_DEVINTERFACE_VDISPLAY_IDD),
        nullptr,
        buf.data(),
        len,
        CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
    if (cr != CR_SUCCESS || buf[0] == L'\0') return false;

    outPath.assign(buf.data());
    return true;
}

void PrintStatus(const VDISPLAY_IDD_STATUS& st) {
    std::printf(
        "version=%u plugged=%u mode=%ux%u@%uHz connector=%u luid=%08x:%08x\n",
        st.version, st.plugged, st.width, st.height, st.refresh_hz,
        st.connector_index, static_cast<unsigned int>(st.adapter_luid_high), st.adapter_luid_low);
    std::fflush(stdout);
}

std::wstring DefaultInfPath() {
    wchar_t exePath[MAX_PATH] = {};
    DWORD n = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        return L"VDisplayIdd.inf";
    }
    std::wstring dir(exePath, n);
    size_t slash = dir.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        dir.resize(slash + 1);
    } else {
        dir.clear();
    }
    return dir + L"VDisplayIdd.inf";
}

bool ResolveFullPath(const std::wstring& input, std::wstring& outFull) {
    wchar_t buf[32768] = {};
    DWORD n = GetFullPathNameW(input.c_str(), static_cast<DWORD>(std::size(buf)), buf, nullptr);
    if (n == 0 || n >= std::size(buf)) return false;
    outFull.assign(buf, n);
    return GetFileAttributesW(outFull.c_str()) != INVALID_FILE_ATTRIBUTES;
}

DWORD RunPnpUtilAddDriver(const std::wstring& fullInfPath) {
    wchar_t sysDir[MAX_PATH] = {};
    UINT sysLen = GetSystemDirectoryW(sysDir, MAX_PATH);
    std::wstring pnputil = (sysLen > 0 && sysLen < MAX_PATH)
        ? (std::wstring(sysDir, sysLen) + L"\\pnputil.exe")
        : L"pnputil.exe";

    std::wstring cmdLine = L"\"" + pnputil + L"\" /add-driver \"" + fullInfPath + L"\" /install";
    std::vector<wchar_t> mutableCmd(cmdLine.begin(), cmdLine.end());
    mutableCmd.push_back(L'\0');

    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};

    if (!CreateProcessW(pnputil.c_str(), mutableCmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        return GetLastError();
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return exitCode;
}

bool HasVDisplayHardwareId(HDEVINFO devInfoSet, SP_DEVINFO_DATA& devInfoData) {
    DWORD dataType = 0;
    DWORD requiredBytes = 0;
    SetupDiGetDeviceRegistryPropertyW(
        devInfoSet, &devInfoData, SPDRP_HARDWAREID, &dataType, nullptr, 0, &requiredBytes);
    if (requiredBytes < sizeof(wchar_t)) return false;

    std::vector<wchar_t> buf((requiredBytes / sizeof(wchar_t)) + 2, L'\0');
    if (!SetupDiGetDeviceRegistryPropertyW(
            devInfoSet,
            &devInfoData,
            SPDRP_HARDWAREID,
            &dataType,
            reinterpret_cast<PBYTE>(buf.data()),
            static_cast<DWORD>(buf.size() * sizeof(wchar_t)),
            nullptr)) {
        return false;
    }

    const wchar_t* p = buf.data();
    while (*p != L'\0') {
        if (_wcsicmp(p, VDISPLAY_IDD_HWID_ROOT) == 0 || _wcsicmp(p, VDISPLAY_IDD_HWID_SW) == 0) {
            return true;
        }
        p += std::wcslen(p) + 1;
    }
    return false;
}

int CmdInstall(const std::wstring& infArg) {
    std::wstring fullInfPath;
    if (!ResolveFullPath(infArg, fullInfPath)) {
        std::fwprintf(stderr, L"INF file not found: %ls\n", infArg.c_str());
        return 1;
    }

    DWORD pnpRc = RunPnpUtilAddDriver(fullInfPath);
    if (pnpRc != 0 && pnpRc != ERROR_SUCCESS_REBOOT_REQUIRED && pnpRc != ERROR_NO_MORE_ITEMS) {
        std::fprintf(stderr, "pnputil /add-driver failed (exit %lu). Run as Administrator.\n", pnpRc);
        return 1;
    }

    std::wstring existingPath;
    if (FindDeviceInterface(existingPath)) {
        BOOL rebootRequired = FALSE;
        UpdateDriverForPlugAndPlayDevicesW(nullptr, VDISPLAY_IDD_HWID_ROOT, fullInfPath.c_str(), INSTALLFLAG_FORCE, &rebootRequired);
        std::printf("vdisplay-idd adapter already present and driver updated.\n");
        return 0;
    }

    HDEVINFO devInfoSet = SetupDiCreateDeviceInfoList(&kDisplayClassGuid, nullptr);
    if (devInfoSet == INVALID_HANDLE_VALUE) {
        std::fprintf(stderr, "SetupDiCreateDeviceInfoList failed: %lu\n", GetLastError());
        return 1;
    }

    SP_DEVINFO_DATA devInfoData = {};
    devInfoData.cbSize = sizeof(devInfoData);
    if (!SetupDiCreateDeviceInfoW(
            devInfoSet,
            L"Display",
            &kDisplayClassGuid,
            L"vdisplay-idd Virtual Display Adapter",
            nullptr,
            DICD_GENERATE_ID,
            &devInfoData)) {
        DWORD err = GetLastError();
        SetupDiDestroyDeviceInfoList(devInfoSet);
        std::fprintf(stderr, "SetupDiCreateDeviceInfoW failed: %lu\n", err);
        return 1;
    }

    // Double-null-terminated REG_MULTI_SZ hardware ID list.
    const wchar_t hwidList[] = L"Root\\VDisplayIdd\0";
    if (!SetupDiSetDeviceRegistryPropertyW(
            devInfoSet,
            &devInfoData,
            SPDRP_HARDWAREID,
            reinterpret_cast<const BYTE*>(hwidList),
            static_cast<DWORD>(sizeof(hwidList)))) {
        DWORD err = GetLastError();
        SetupDiDestroyDeviceInfoList(devInfoSet);
        std::fprintf(stderr, "SetupDiSetDeviceRegistryPropertyW failed: %lu\n", err);
        return 1;
    }

    if (!SetupDiCallClassInstaller(DIF_REGISTERDEVICE, devInfoSet, &devInfoData)) {
        DWORD err = GetLastError();
        SetupDiDestroyDeviceInfoList(devInfoSet);
        std::fprintf(stderr, "SetupDiCallClassInstaller(DIF_REGISTERDEVICE) failed: %lu\n", err);
        return 1;
    }

    BOOL rebootRequired = FALSE;
    BOOL updated = UpdateDriverForPlugAndPlayDevicesW(
        nullptr,
        VDISPLAY_IDD_HWID_ROOT,
        fullInfPath.c_str(),
        INSTALLFLAG_FORCE,
        &rebootRequired);
    DWORD updateErr = updated ? 0 : GetLastError();

    if (!updated) {
        // Roll back the orphaned root node if binding failed.
        SetupDiCallClassInstaller(DIF_REMOVE, devInfoSet, &devInfoData);
        SetupDiDestroyDeviceInfoList(devInfoSet);
        std::fprintf(stderr, "UpdateDriverForPlugAndPlayDevicesW failed: %lu\n", updateErr);
        return 1;
    }

    SetupDiDestroyDeviceInfoList(devInfoSet);
    std::printf("vdisplay-idd installed successfully%s.\n", rebootRequired ? " (reboot required)" : "");
    return 0;
}

int CmdUninstall() {
    // Best-effort unplug before removing the root adapter.
    std::wstring ifacePath;
    if (FindDeviceInterface(ifacePath)) {
        HANDLE h = CreateFileW(
            ifacePath.c_str(), GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            VDISPLAY_IDD_STATUS st = {};
            DWORD returned = 0;
            DeviceIoControl(h, IOCTL_VDISPLAY_IDD_UNPLUG, nullptr, 0, &st, sizeof(st), &returned, nullptr);
            CloseHandle(h);
        }
    }

    HDEVINFO devInfoSet = SetupDiGetClassDevsW(nullptr, L"ROOT", nullptr, DIGCF_ALLCLASSES);
    if (devInfoSet == INVALID_HANDLE_VALUE) {
        std::fprintf(stderr, "SetupDiGetClassDevsW failed: %lu\n", GetLastError());
        return 1;
    }

    DWORD removedCount = 0;
    DWORD failedCount = 0;
    SP_DEVINFO_DATA devInfoData = {};
    devInfoData.cbSize = sizeof(devInfoData);

    for (DWORD i = 0; SetupDiEnumDeviceInfo(devInfoSet, i, &devInfoData); ++i) {
        if (!HasVDisplayHardwareId(devInfoSet, devInfoData)) continue;
        if (SetupDiCallClassInstaller(DIF_REMOVE, devInfoSet, &devInfoData)) {
            ++removedCount;
        } else {
            ++failedCount;
            std::fprintf(stderr, "Failed to remove vdisplay-idd device node: %lu\n", GetLastError());
        }
    }

    SetupDiDestroyDeviceInfoList(devInfoSet);
    if (failedCount > 0) {
        return 1;
    }
    std::printf("Removed %lu vdisplay-idd adapter instance(s).\n", removedCount);
    return 0;
}

bool ParseModeArgs(int argc, wchar_t** argv, VDISPLAY_IDD_MODE_REQ& req, bool persist) {
    if (argc < 4) return false;
    req = {};
    req.width = static_cast<uint32_t>(std::wcstoul(argv[2], nullptr, 10));
    req.height = static_cast<uint32_t>(std::wcstoul(argv[3], nullptr, 10));
    req.refresh_hz = 60u;
    if (argc >= 5 && argv[4][0] != L'-') {
        req.refresh_hz = static_cast<uint32_t>(std::wcstoul(argv[4], nullptr, 10));
    }
    if (persist) {
        req.flags |= VDISPLAY_IDD_FLAG_PERSIST;
    }
    for (int i = 4; i < argc; ++i) {
        if (_wcsicmp(argv[i], L"--replug") == 0) {
            req.flags |= VDISPLAY_IDD_FLAG_FORCE_REPLUG;
        }
    }
    return req.width > 0 && req.height > 0;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) {
        PrintUsage();
        return 2;
    }

    if (_wcsicmp(argv[1], L"install") == 0) {
        std::wstring infPath = (argc >= 3) ? std::wstring(argv[2]) : DefaultInfPath();
        return CmdInstall(infPath);
    }
    if (_wcsicmp(argv[1], L"uninstall") == 0) {
        return CmdUninstall();
    }

    std::wstring path;
    if (!FindDeviceInterface(path)) {
        std::fprintf(stderr, "vdisplay-idd device interface not found. Run 'iddctl install' first.\n");
        return 1;
    }

    HANDLE h = CreateFileW(
        path.c_str(), GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        std::fprintf(stderr, "CreateFileW failed: %lu\n", GetLastError());
        return 1;
    }

    VDISPLAY_IDD_STATUS st = {};
    DWORD returned = 0;
    BOOL ok = FALSE;

    if (_wcsicmp(argv[1], L"status") == 0) {
        ok = DeviceIoControl(h, IOCTL_VDISPLAY_IDD_PING, nullptr, 0, &st, sizeof(st), &returned, nullptr);
    } else if (_wcsicmp(argv[1], L"unplug") == 0) {
        ok = DeviceIoControl(h, IOCTL_VDISPLAY_IDD_UNPLUG, nullptr, 0, &st, sizeof(st), &returned, nullptr);
    } else if (_wcsicmp(argv[1], L"set") == 0) {
        VDISPLAY_IDD_MODE_REQ req = {};
        if (!ParseModeArgs(argc, argv, req, true)) {
            CloseHandle(h);
            PrintUsage();
            return 2;
        }
        ok = DeviceIoControl(h, IOCTL_VDISPLAY_IDD_SET_MODE, &req, sizeof(req), &st, sizeof(st), &returned, nullptr);
    } else if (_wcsicmp(argv[1], L"hold") == 0) {
        VDISPLAY_IDD_MODE_REQ req = {};
        if (!ParseModeArgs(argc, argv, req, false)) {
            CloseHandle(h);
            PrintUsage();
            return 2;
        }
        ok = DeviceIoControl(h, IOCTL_VDISPLAY_IDD_SET_MODE, &req, sizeof(req), &st, sizeof(st), &returned, nullptr);
        if (!ok) {
            DWORD err = GetLastError();
            CloseHandle(h);
            std::fprintf(stderr, "DeviceIoControl failed: %lu\n", err);
            return 1;
        }
        PrintStatus(st);
        g_StopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);
        std::printf("Holding virtual display active (press Ctrl+C to unplug)...\n");
        std::fflush(stdout);
        if (g_StopEvent) {
            WaitForSingleObject(g_StopEvent, INFINITE);
            CloseHandle(g_StopEvent);
            g_StopEvent = nullptr;
        }
        // Closing the owning handle triggers automatic unplug in the driver.
        CloseHandle(h);
        return 0;
    } else {
        CloseHandle(h);
        PrintUsage();
        return 2;
    }

    DWORD err = ok ? 0 : GetLastError();
    CloseHandle(h);
    if (!ok) {
        std::fprintf(stderr, "DeviceIoControl failed: %lu\n", err);
        return 1;
    }
    PrintStatus(st);
    return 0;
}
