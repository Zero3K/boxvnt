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

static BOOL PublishMode(const BOXV_HOST_MODE *hostMode, unsigned long generation)
{
    HKEY key;
    LONG result;
    BOXV_RESIZE_MODE mode;

    mode.Magic = BOXV_RESIZE_MODE_MAGIC;
    mode.Version = BOXV_RESIZE_MODE_VERSION;
    mode.Width = hostMode->Width;
    mode.Height = hostMode->Height;
    mode.BitsPerPixel = hostMode->BitsPerPixel;
    mode.Generation = generation;

    result = RegCreateKeyExW(HKEY_LOCAL_MACHINE, RESIZE_REGISTRY_KEY, 0, NULL,
                             REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, NULL,
                             &key, NULL);
    if (result != ERROR_SUCCESS) {
        SetLastError((DWORD)result);
        return FALSE;
    }

    result = RegSetValueExW(key, BOXV_RESIZE_MODE_VALUE, 0, REG_BINARY,
                            (const BYTE *)&mode, sizeof(mode));
    RegCloseKey(key);
    if (result != ERROR_SUCCESS) {
        SetLastError((DWORD)result);
        return FALSE;
    }
    return TRUE;
}

static LONG ApplyMode(const BOXV_HOST_MODE *hostMode)
{
    DEVMODEW mode;
    DEVMODEW current;

    ZeroMemory(&mode, sizeof(mode));
    mode.dmSize = sizeof(mode);

    /* Force GDI to ask the miniport for its current mode list again. */
    EnumDisplaySettingsW(NULL, ENUM_REFRESH_MODES, &mode);

    ZeroMemory(&current, sizeof(current));
    current.dmSize = sizeof(current);
    if (!EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &current))
        return DISP_CHANGE_FAILED;

    mode.dmPelsWidth = hostMode->Width;
    mode.dmPelsHeight = hostMode->Height;
    mode.dmBitsPerPel = hostMode->BitsPerPixel;
    mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL;

    return ChangeDisplaySettingsExW(NULL, &mode, NULL, 0, NULL);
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
