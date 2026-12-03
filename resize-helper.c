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
#define ENUM_REFRESH_MODES 0x00FFFFFF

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
        if (index >= 64) {
            fwprintf(stderr, L"  ...\n");
            break;
        }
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

int wmain(void)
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
        return 1;
    }

    wprintf(L"Polling VirtualBox display-change requests. Keep this program "
            L"running in the interactive desktop session.\n");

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

        Sleep(RESIZE_POLL_MS);
    }
}
