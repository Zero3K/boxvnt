#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <stdio.h>
#include "resize_protocol.h"

#ifdef _MSC_VER
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "advapi32.lib")
#endif

#define RESIZE_DRIVER_PATH L"\\\\.\\BoxVmmDev"
#define RESIZE_REGISTRY_KEY L"SYSTEM\\CurrentControlSet\\Services\\vidmini\\Device0"
#define RESIZE_POLL_MS 500
#define RESIZE_SERVICE_NAME L"BoxVResize"
#define ENUM_REFRESH_MODES 0x00FFFFFF

static SERVICE_STATUS_HANDLE serviceHandle;
static SERVICE_STATUS serviceStatus;
static HANDLE stopEvent;

static BOOL IsSupportedBpp(unsigned long bpp)
{
    return bpp == 8 || bpp == 15 || bpp == 16 || bpp == 24 || bpp == 32;
}

static BOOL GetPrimaryDevice(DISPLAY_DEVICEW *device)
{
    DWORD index;

    for (index = 0; ; ++index) {
        ZeroMemory(device, sizeof(*device));
        device->cb = sizeof(*device);
        if (!EnumDisplayDevicesW(NULL, index, device, 0))
            return FALSE;
        if (device->StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE)
            return TRUE;
    }
}

static BOOL WriteModeToKey(HKEY root, const WCHAR *path, const BOXV_RESIZE_MODE *mode)
{
    HKEY key;
    LONG result;

    result = RegCreateKeyExW(root, path, 0, NULL, REG_OPTION_NON_VOLATILE,
                             KEY_SET_VALUE, NULL, &key, NULL);
    if (result != ERROR_SUCCESS) {
        SetLastError((DWORD)result);
        return FALSE;
    }

    result = RegSetValueExW(key, BOXV_RESIZE_MODE_VALUE, 0, REG_BINARY,
                            (const BYTE *)mode, sizeof(*mode));
    RegCloseKey(key);
    if (result != ERROR_SUCCESS) {
        SetLastError((DWORD)result);
        return FALSE;
    }
    return TRUE;
}

/* The miniport reads the value through the video port, which resolves it to
 * the adapter's own key (the DeviceKey reported by GDI). Publish to both that
 * key and the Services\vidmini\Device0 path so either layout works.
 */
static BOOL PublishMode(const BOXV_HOST_MODE *hostMode, unsigned long generation)
{
    static const WCHAR machinePrefix[] = L"\\Registry\\Machine\\";
    DISPLAY_DEVICEW device;
    BOXV_RESIZE_MODE mode;
    BOOL ok;

    mode.Magic = BOXV_RESIZE_MODE_MAGIC;
    mode.Version = BOXV_RESIZE_MODE_VERSION;
    mode.Width = hostMode->Width;
    mode.Height = hostMode->Height;
    mode.BitsPerPixel = hostMode->BitsPerPixel;
    mode.Generation = generation;

    ok = WriteModeToKey(HKEY_LOCAL_MACHINE, RESIZE_REGISTRY_KEY, &mode);

    if (GetPrimaryDevice(&device) &&
        _wcsnicmp(device.DeviceKey, machinePrefix,
                  sizeof(machinePrefix) / sizeof(WCHAR) - 1) == 0) {
        if (WriteModeToKey(HKEY_LOCAL_MACHINE,
                           device.DeviceKey + sizeof(machinePrefix) / sizeof(WCHAR) - 1,
                           &mode))
            ok = TRUE;
    }
    return ok;
}

static void DumpModes(const WCHAR *deviceName)
{
    DEVMODEW mode;
    DWORD index;

    fwprintf(stderr, L"Modes currently offered by the driver:\n");
    for (index = 0; ; ++index) {
        ZeroMemory(&mode, sizeof(mode));
        mode.dmSize = sizeof(mode);
        if (!EnumDisplaySettingsW(deviceName, index, &mode))
            break;
        fwprintf(stderr, L"  %lux%lux%lu\n", mode.dmPelsWidth,
                 mode.dmPelsHeight, mode.dmBitsPerPel);
    }
}

static LONG ApplyMode(const BOXV_HOST_MODE *hostMode)
{
    DISPLAY_DEVICEW device;
    DEVMODEW mode;
    LONG result;
    const WCHAR *deviceName = NULL;

    if (GetPrimaryDevice(&device))
        deviceName = device.DeviceName;

    /* Force GDI to ask the miniport for its current mode list again. */
    ZeroMemory(&mode, sizeof(mode));
    mode.dmSize = sizeof(mode);
    EnumDisplaySettingsW(deviceName, ENUM_REFRESH_MODES, &mode);

    ZeroMemory(&mode, sizeof(mode));
    mode.dmSize = sizeof(mode);
    if (!EnumDisplaySettingsW(deviceName, ENUM_CURRENT_SETTINGS, &mode))
        return DISP_CHANGE_FAILED;

    mode.dmPelsWidth = hostMode->Width;
    mode.dmPelsHeight = hostMode->Height;
    mode.dmBitsPerPel = hostMode->BitsPerPixel;
    mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL;

    result = ChangeDisplaySettingsExW(deviceName, &mode, NULL,
                                      CDS_UPDATEREGISTRY | CDS_NORESET, NULL);
    if (result == DISP_CHANGE_SUCCESSFUL)
        result = ChangeDisplaySettingsExW(NULL, NULL, NULL, 0, NULL);
    if (result != DISP_CHANGE_SUCCESSFUL)
        DumpModes(deviceName);
    return result;
}

static BOOL CompleteMode(BOXV_HOST_MODE *hostMode)
{
    DEVMODEW current;

    ZeroMemory(&current, sizeof(current));
    current.dmSize = sizeof(current);
    if (!EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &current))
        return FALSE;

    if (hostMode->Width == 0)
        hostMode->Width = current.dmPelsWidth;
    if (hostMode->Height == 0)
        hostMode->Height = current.dmPelsHeight;
    if (hostMode->BitsPerPixel == 0)
        hostMode->BitsPerPixel = current.dmBitsPerPel;
    return TRUE;
}

static BOOL IsArg(const WCHAR *arg, const WCHAR *name)
{
    if (*arg == L'-' || *arg == L'/')
        ++arg;
    if (*arg == L'-')
        ++arg;
    return _wcsicmp(arg, name) == 0;
}

static void SetServiceState(DWORD state, DWORD error)
{
    serviceStatus.dwCurrentState = state;
    serviceStatus.dwWin32ExitCode = error;
    serviceStatus.dwControlsAccepted =
        state == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP : 0;
    SetServiceStatus(serviceHandle, &serviceStatus);
}

static void WINAPI ServiceControl(DWORD control)
{
    if (control == SERVICE_CONTROL_STOP && stopEvent != NULL)
        SetEvent(stopEvent);
}

static int InstallService(void)
{
    WCHAR path[MAX_PATH];
    WCHAR command[MAX_PATH + 32];
    DWORD length = GetModuleFileNameW(NULL, path, MAX_PATH);
    SC_HANDLE manager;
    SC_HANDLE service;

    if (length == 0 || length >= MAX_PATH) {
        fwprintf(stderr, L"Cannot determine the program path.\n");
        return 1;
    }
    _snwprintf(command, sizeof(command) / sizeof(WCHAR), L"\"%s\" --service", path);
    command[sizeof(command) / sizeof(WCHAR) - 1] = 0;

    manager = OpenSCManagerW(NULL, NULL, SC_MANAGER_CREATE_SERVICE);
    if (manager == NULL) {
        fwprintf(stderr, L"Cannot open the service manager (error %lu).\n",
                 GetLastError());
        return 1;
    }
    service = CreateServiceW(manager, RESIZE_SERVICE_NAME, RESIZE_SERVICE_NAME,
                             SERVICE_START | SERVICE_STOP | DELETE,
                             SERVICE_WIN32_OWN_PROCESS | SERVICE_INTERACTIVE_PROCESS,
                             SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, command,
                             NULL, NULL, NULL, NULL, NULL);
    if (service == NULL && GetLastError() == ERROR_SERVICE_EXISTS)
        service = OpenServiceW(manager, RESIZE_SERVICE_NAME,
                               SERVICE_START | SERVICE_STOP | DELETE);
    if (service == NULL) {
        fwprintf(stderr, L"Cannot create the resize service (error %lu).\n",
                 GetLastError());
        CloseServiceHandle(manager);
        return 1;
    }
    if (!StartServiceW(service, 0, NULL) &&
        GetLastError() != ERROR_SERVICE_ALREADY_RUNNING) {
        fwprintf(stderr, L"Cannot start the resize service (error %lu).\n",
                 GetLastError());
        CloseServiceHandle(service);
        CloseServiceHandle(manager);
        return 1;
    }
    CloseServiceHandle(service);
    CloseServiceHandle(manager);
    wprintf(L"Resize service installed and started.\n");
    return 0;
}

static int UninstallService(void)
{
    SC_HANDLE manager = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    SC_HANDLE service;
    SERVICE_STATUS status;

    if (manager == NULL) {
        fwprintf(stderr, L"Cannot open the service manager (error %lu).\n",
                 GetLastError());
        return 1;
    }
    service = OpenServiceW(manager, RESIZE_SERVICE_NAME, SERVICE_STOP | DELETE);
    if (service == NULL && GetLastError() == ERROR_SERVICE_DOES_NOT_EXIST) {
        CloseServiceHandle(manager);
        wprintf(L"Resize service is not installed.\n");
        return 0;
    }
    if (service == NULL) {
        fwprintf(stderr, L"Cannot open the resize service (error %lu).\n",
                 GetLastError());
        CloseServiceHandle(manager);
        return 1;
    }
    if (!ControlService(service, SERVICE_CONTROL_STOP, &status) &&
        GetLastError() != ERROR_SERVICE_NOT_ACTIVE) {
        fwprintf(stderr, L"Cannot stop the resize service (error %lu).\n",
                 GetLastError());
        CloseServiceHandle(service);
        CloseServiceHandle(manager);
        return 1;
    }
    if (!DeleteService(service)) {
        fwprintf(stderr, L"Cannot remove the resize service (error %lu).\n",
                 GetLastError());
        CloseServiceHandle(service);
        CloseServiceHandle(manager);
        return 1;
    }
    CloseServiceHandle(service);
    CloseServiceHandle(manager);
    wprintf(L"Resize service removed.\n");
    return 0;
}

static void RunResizeLoop(void)
{
    HANDLE device;
    BOXV_HOST_MODE lastMode;
    unsigned long generation = GetTickCount();
    BOOL haveLastMode = FALSE;

    device = CreateFileW(RESIZE_DRIVER_PATH, GENERIC_READ,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (device == INVALID_HANDLE_VALUE) {
        fwprintf(stderr, L"Cannot open the VMMDev resize driver (error %lu).\n",
                 GetLastError());
        return;
    }

    wprintf(L"Polling VirtualBox display-change requests.\n");

    for (;;) {
        BOXV_HOST_MODE hostMode;
        DWORD returned = 0;
        BOOL success;

        ZeroMemory(&hostMode, sizeof(hostMode));
        success = DeviceIoControl(device, BOXV_IOCTL_QUERY_RESIZE, NULL, 0,
                                  &hostMode, sizeof(hostMode), &returned, NULL);
        if (success && returned == sizeof(hostMode) && CompleteMode(&hostMode) &&
            hostMode.Display == 0 &&
            hostMode.Width > 0 && hostMode.Width <= 16384 &&
            hostMode.Height > 0 && hostMode.Height <= 16384 &&
            IsSupportedBpp(hostMode.BitsPerPixel) &&
            (!haveLastMode || hostMode.Width != lastMode.Width ||
             hostMode.Height != lastMode.Height ||
             hostMode.BitsPerPixel != lastMode.BitsPerPixel)) {

            lastMode = hostMode;
            haveLastMode = TRUE;
            ++generation;

            if (!PublishMode(&hostMode, generation)) {
                fwprintf(stderr, L"Cannot publish %lux%lux%lu (error %lu).\n",
                         hostMode.Width, hostMode.Height, hostMode.BitsPerPixel,
                         GetLastError());
            } else {
                LONG result = ApplyMode(&hostMode);
                if (result == DISP_CHANGE_SUCCESSFUL) {
                    wprintf(L"Changed display to %lux%lux%lu.\n",
                            hostMode.Width, hostMode.Height,
                            hostMode.BitsPerPixel);
                } else {
                    fwprintf(stderr, L"Windows rejected %lux%lux%lu "
                             L"(ChangeDisplaySettingsEx=%ld).\n",
                             hostMode.Width, hostMode.Height,
                             hostMode.BitsPerPixel, result);
                }
            }
        } else if (!success && GetLastError() != ERROR_NO_MORE_ITEMS) {
            fwprintf(stderr, L"VMMDev query failed (error %lu).\n", GetLastError());
        }

        if (WaitForSingleObject(stopEvent, RESIZE_POLL_MS) != WAIT_TIMEOUT)
            break;
    }
    CloseHandle(device);
}

static void WINAPI ServiceMain(DWORD argc, WCHAR **argv)
{
    UNREFERENCED_PARAMETER(argc);
    UNREFERENCED_PARAMETER(argv);
    serviceHandle = RegisterServiceCtrlHandlerW(RESIZE_SERVICE_NAME,
                                                ServiceControl);
    if (serviceHandle == NULL)
        return;
    ZeroMemory(&serviceStatus, sizeof(serviceStatus));
    serviceStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    SetServiceState(SERVICE_START_PENDING, NO_ERROR);
    stopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (stopEvent == NULL) {
        SetServiceState(SERVICE_STOPPED, GetLastError());
        return;
    }
    SetServiceState(SERVICE_RUNNING, NO_ERROR);
    RunResizeLoop();
    CloseHandle(stopEvent);
    stopEvent = NULL;
    SetServiceState(SERVICE_STOPPED, NO_ERROR);
}

int wmain(int argc, WCHAR **argv)
{
    SERVICE_TABLE_ENTRYW table[] = {
        { RESIZE_SERVICE_NAME, ServiceMain },
        { NULL, NULL }
    };

    if (argc > 1) {
        if (IsArg(argv[1], L"install"))
            return InstallService();
        if (IsArg(argv[1], L"uninstall"))
            return UninstallService();
        if (!IsArg(argv[1], L"service")) {
            fwprintf(stderr, L"Usage: resize-helper [install | uninstall]\n");
            return 1;
        }
    }
    if (!StartServiceCtrlDispatcherW(table)) {
        fwprintf(stderr, L"Cannot connect to the service controller (error %lu).\n",
                 GetLastError());
        return 1;
    }
    return 0;
}
