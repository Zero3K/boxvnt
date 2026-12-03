
 Windows NT Video Miniport
 -------------------------

 This video miniport driver supports the virtual (S)VGA chip supported by the
VirtualBox hypervisor. It may also work with bochs and qemu, but this has not
been tested; small changes to the source code may be required.

 An optional resize bridge is provided for 32-bit and 64-bit Windows XP,
Server 2003, and Windows 7. It receives VirtualBox VMMDev display-change
requests without requiring Guest Additions, publishes the requested mode to
this miniport, and asks Windows to change the display mode. Windows versions
after Windows 7 are not supported by this bridge.


 Supported Windows Versions

 The miniport targets Windows NT x86 versions from the original NT 3.1 through
Windows 7, and AMD64 versions from Windows XP/Server 2003 x64 through Windows 7.
Windows 8 and later do not support XPDM display drivers. Windows XP and above
ships with a VGA/VESA driver which provides
similar functionality, but blocks power management (hibernation).


 Installation

 The installation method depends on Windows version used. For Windows NT 3.1,
the Setup applet must be used. For all other versions, the display property
dialog should be used. There are two versions of the INF file: oemsetup.inf
for Windows NT 3.x and vidmini.inf for Windows NT 4 and later versions.

 IMPORTANT: For Windows NT 3.x, the framebuf.dll library provided on the NT
installation media is required and should be copied to the directory which
contains the INF file. For Windows NT 4.0 and later, framebuf.dll
is already preinstalled on the system.

 Windows Vista and Windows 7 use the INF's XPDM feature score. Use the updated
INF when reinstalling; an older package may already be cached in the driver
store. This source tree does not include a signed catalog or signed driver.
For normal installation on 64-bit Windows Vista and Windows 7, build the x64
driver and prepare and sign the driver package using a certificate trusted by
the target system. A feature score does not bypass driver-signing requirements.


 Implementation Overview

 The source code is split into two parts: The boxv module (boxv*) and the
miniport proper (videomp*). The boxv module provides a simple collection of
routines to set arbitrary 8/16/24/32bpp modes on the VirtualBox/qemu/bochs
virtual SVGA chip. The vidmini module implements the Windows NT video
miniport interface.

 The miniport only provides minimal mode setting and palette access interface
since the virtual hardware does not support hardware cursors etc. All drawing
is left to framebuf.dll, the default Windows NT framebuffer display driver.

 Automatic resizing requires all three components: this video miniport, the
optional `resize-driver` VMMDev PnP driver, and `resize-helper.exe`. The VMMDev
driver binds to the separate `PCI\VEN_80EE&DEV_CAFE` device; it does not claim
the video adapter's resources. Install `resize-driver\vmmdev.inf` and its
driver, then build and run the helper in the interactive desktop session with
administrative rights. The helper needs permission to write the `vidmini`
service's `Device0` registry key. Keep it running while using the VM.
 Run `resize-helper.exe install` (as administrator) to add an autorun entry that
starts it with no window at logon and to relaunch it immediately with no window;
`resize-helper.exe uninstall` removes the entry.

 Install the driver on the real PCI device, not on a manually added or root-enumerated
device. In Device Manager, find the device with hardware ID PCI\VEN_80EE&DEV_CAFE
(usually "Base System Device" or "PCI Device"), choose Update Driver, and browse to
`resize-driver`. A device with an instance ID starting with ROOT\ has no I/O port
resources, so the driver fails to start with problem code 10 (CM_PROB_FAILED_START).

 The bridge uses VirtualBox's VMMDev request interface and polls for the
primary display's latest requested mode. It is intended to be the VMMDev
device's driver when Guest Additions are not installed; do not bind it at the
same time as `VBoxGuest.sys`. Display requests are rejected if the framebuffer
cannot hold them, the requested color depth is unsupported, or the host does
not advertise unrestricted horizontal widths. On VirtualBox versions without
the any-width capability, widths must be divisible by 8 and therefore cannot
always match the host window exactly.

 Build the VMMDev bridge from the WDK 7.1 Build Environment matching the target
architecture (x86 or x64) by changing to `resize-driver` and running `build -cZ`.
The x86 user-mode helper can be built with an x86 Windows SDK/Visual C compiler,
for example:

`cl /W4 /O2 resize-helper.c` (the required libraries are linked automatically)

 The VMMDev protocol and XPDM mode-list refresh behavior have not been tested
on the supported guest versions in this environment. Validate installation,
mode enumeration, and live resizing in x86 and x64 XP, Server 2003, or Windows
7 VMs before relying on the bridge.

 Please refer to the Windows NT DDK for documentation on the video miniport
interface.


 Building

 The miniport is designed to be built with the Windows Driver Kit (WDK)
version 7.1.0. Open the WDK 7.1 Build Environment matching the target
architecture (x86 or x64), change to the source directory, and run `build -cZ`.
The resulting `boxvideo.sys` is placed in the WDK object directory.


 Licensing

 The source code is published under the MIT license.
