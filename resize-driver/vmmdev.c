#include <ntddk.h>
#include "resize_protocol.h"

#define VMMDEV_PORT_OFF_REQUEST 0
#define VMMDEV_REQ_HEADER_VERSION 0x00010001
#define VMMDEV_REQ_REPORT_GUEST_INFO 50
#define VMMDEV_INTERFACE_VERSION 0x00010004
#define VMMDEV_REQ_GET_DISPLAY_CHANGE 51
#define VMMDEV_REQ_GET_DISPLAY_CHANGE2 54
#define VMMDEV_REQ_REPORT_GUEST_CAPABILITIES 55
#define VMMDEV_GUEST_SUPPORTS_GRAPHICS 0x00000004

typedef struct {
    ULONG Size;
    ULONG Version;
    ULONG RequestType;
    LONG  Rc;
    ULONG Reserved;
    ULONG Requestor;
} VMMDEV_REQUEST_HEADER;

typedef struct {
    VMMDEV_REQUEST_HEADER Header;
    ULONG Xres;
    ULONG Yres;
    ULONG Bpp;
    ULONG EventAck;
    ULONG Display;
} VMMDEV_DISPLAY_CHANGE2;

typedef struct {
    VMMDEV_REQUEST_HEADER Header;
    ULONG Xres;
    ULONG Yres;
    ULONG Bpp;
    ULONG EventAck;
} VMMDEV_DISPLAY_CHANGE;

typedef struct {
    VMMDEV_REQUEST_HEADER Header;
    ULONG Capabilities;
} VMMDEV_REPORT_CAPABILITIES;

typedef struct {
    VMMDEV_REQUEST_HEADER Header;
    ULONG InterfaceVersion;
    ULONG OsType;
} VMMDEV_REPORT_GUEST_INFO;

typedef struct {
    PDEVICE_OBJECT LowerDevice;
    ULONG_PTR PortBase;
    PVOID RequestBuffer;
    BOOLEAN Started;
    FAST_MUTEX RequestLock;
} VMMDEV_DEVICE_EXTENSION, *PVMMDEV_DEVICE_EXTENSION;

static UNICODE_STRING g_DeviceName = RTL_CONSTANT_STRING(L"\\Device\\BoxVmmDev");
static UNICODE_STRING g_SymbolicLink = RTL_CONSTANT_STRING(L"\\DosDevices\\BoxVmmDev");

static NTSTATUS VmmSyncCompletion(PDEVICE_OBJECT DeviceObject, PIRP Irp,
                                  PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Irp);
    KeSetEvent((PKEVENT)Context, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static NTSTATUS VmmPower(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PVMMDEV_DEVICE_EXTENSION extension = DeviceObject->DeviceExtension;
    PoStartNextPowerIrp(Irp);
    IoSkipCurrentIrpStackLocation(Irp);
    return PoCallDriver(extension->LowerDevice, Irp);
}

static NTSTATUS VmmForwardSynchronously(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    KEVENT event;
    NTSTATUS status;

    KeInitializeEvent(&event, NotificationEvent, FALSE);
    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp, VmmSyncCompletion, &event, TRUE, TRUE, TRUE);
    status = IoCallDriver(DeviceObject, Irp);
    if (status == STATUS_PENDING) {
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
    }
    return Irp->IoStatus.Status;
}

static NTSTATUS VmmPassThrough(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PVMMDEV_DEVICE_EXTENSION extension = DeviceObject->DeviceExtension;
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(extension->LowerDevice, Irp);
}

static VOID VmmFreeResources(PVMMDEV_DEVICE_EXTENSION Extension)
{
    ExAcquireFastMutex(&Extension->RequestLock);
    Extension->Started = FALSE;
    Extension->PortBase = 0;
    if (Extension->RequestBuffer != NULL) {
        MmFreeContiguousMemory(Extension->RequestBuffer);
        Extension->RequestBuffer = NULL;
    }
    ExReleaseFastMutex(&Extension->RequestLock);
}

static NTSTATUS VmmStartDevice(PVMMDEV_DEVICE_EXTENSION Extension,
                               PCM_RESOURCE_LIST Resources)
{
    PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor;
    ULONG listIndex, resourceIndex;
    PHYSICAL_ADDRESS lowest, highest, boundary;
    VMMDEV_REPORT_CAPABILITIES *capabilities;
    VMMDEV_REPORT_GUEST_INFO *guestInfo;
    PHYSICAL_ADDRESS physical;

    if (Resources == NULL)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    ExAcquireFastMutex(&Extension->RequestLock);
    for (listIndex = 0; listIndex < Resources->Count; ++listIndex) {
        PCM_FULL_RESOURCE_DESCRIPTOR full = &Resources->List[listIndex];
        for (resourceIndex = 0;
             resourceIndex < full->PartialResourceList.Count;
             ++resourceIndex) {
            descriptor = &full->PartialResourceList.PartialDescriptors[resourceIndex];
            if (descriptor->Type == CmResourceTypePort &&
                descriptor->u.Port.Length >= sizeof(ULONG) &&
                descriptor->u.Port.Start.QuadPart <= 0xFFFF) {
                Extension->PortBase = (ULONG_PTR)descriptor->u.Port.Start.QuadPart;
                break;
            }
        }
        if (Extension->PortBase != 0)
            break;
    }

    if (Extension->PortBase == 0) {
        ExReleaseFastMutex(&Extension->RequestLock);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    lowest.QuadPart = 0;
    highest.QuadPart = 0xFFFFFFFF;
    boundary.QuadPart = 0;
    Extension->RequestBuffer = MmAllocateContiguousMemorySpecifyCache(
        sizeof(VMMDEV_DISPLAY_CHANGE2), lowest, highest, boundary, MmNonCached);
    if (Extension->RequestBuffer == NULL) {
        Extension->PortBase = 0;
        ExReleaseFastMutex(&Extension->RequestLock);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /* VMMDev refuses all other requests until the guest reports its info. */
    RtlZeroMemory(Extension->RequestBuffer, sizeof(*guestInfo));
    guestInfo = (VMMDEV_REPORT_GUEST_INFO *)Extension->RequestBuffer;
    guestInfo->Header.Size = sizeof(*guestInfo);
    guestInfo->Header.Version = VMMDEV_REQ_HEADER_VERSION;
    guestInfo->Header.RequestType = VMMDEV_REQ_REPORT_GUEST_INFO;
    guestInfo->Header.Rc = -1;
    guestInfo->InterfaceVersion = VMMDEV_INTERFACE_VERSION;
    guestInfo->OsType = 0;
    physical = MmGetPhysicalAddress(Extension->RequestBuffer);
    WRITE_PORT_ULONG((PULONG)Extension->PortBase, physical.LowPart);
    if (guestInfo->Header.Rc != 0) {
        MmFreeContiguousMemory(Extension->RequestBuffer);
        Extension->RequestBuffer = NULL;
        Extension->PortBase = 0;
        ExReleaseFastMutex(&Extension->RequestLock);
        return STATUS_NOT_SUPPORTED;
    }

    RtlZeroMemory(Extension->RequestBuffer, sizeof(*capabilities));
    capabilities = (VMMDEV_REPORT_CAPABILITIES *)Extension->RequestBuffer;
    capabilities->Header.Size = sizeof(*capabilities);
    capabilities->Header.Version = VMMDEV_REQ_HEADER_VERSION;
    capabilities->Header.RequestType = VMMDEV_REQ_REPORT_GUEST_CAPABILITIES;
    capabilities->Header.Rc = -1;
    capabilities->Capabilities = VMMDEV_GUEST_SUPPORTS_GRAPHICS;
    physical = MmGetPhysicalAddress(Extension->RequestBuffer);
    WRITE_PORT_ULONG((PULONG)Extension->PortBase, physical.LowPart);
    if (capabilities->Header.Rc != 0) {
        MmFreeContiguousMemory(Extension->RequestBuffer);
        Extension->RequestBuffer = NULL;
        Extension->PortBase = 0;
        ExReleaseFastMutex(&Extension->RequestLock);
        return STATUS_NOT_SUPPORTED;
    }

    Extension->Started = TRUE;
    ExReleaseFastMutex(&Extension->RequestLock);
    return STATUS_SUCCESS;
}

static NTSTATUS VmmQueryDisplayChange(PVMMDEV_DEVICE_EXTENSION Extension,
                                      BOXV_HOST_MODE *Mode)
{
    VMMDEV_DISPLAY_CHANGE2 *request2;
    VMMDEV_DISPLAY_CHANGE *request;
    PHYSICAL_ADDRESS physical;

    ExAcquireFastMutex(&Extension->RequestLock);
    if (!Extension->Started || Extension->RequestBuffer == NULL) {
        ExReleaseFastMutex(&Extension->RequestLock);
        return STATUS_DEVICE_NOT_READY;
    }
    RtlZeroMemory(Extension->RequestBuffer, sizeof(VMMDEV_DISPLAY_CHANGE2));
    request2 = (VMMDEV_DISPLAY_CHANGE2 *)Extension->RequestBuffer;
    request2->Header.Size = sizeof(*request2);
    request2->Header.Version = VMMDEV_REQ_HEADER_VERSION;
    request2->Header.RequestType = VMMDEV_REQ_GET_DISPLAY_CHANGE2;
    request2->Header.Rc = -1;
    physical = MmGetPhysicalAddress(Extension->RequestBuffer);
    WRITE_PORT_ULONG((PULONG)Extension->PortBase, physical.LowPart);

    if (request2->Header.Rc != 0) {
        RtlZeroMemory(Extension->RequestBuffer, sizeof(VMMDEV_DISPLAY_CHANGE));
        request = (VMMDEV_DISPLAY_CHANGE *)Extension->RequestBuffer;
        request->Header.Size = sizeof(*request);
        request->Header.Version = VMMDEV_REQ_HEADER_VERSION;
        request->Header.RequestType = VMMDEV_REQ_GET_DISPLAY_CHANGE;
        request->Header.Rc = -1;
        physical = MmGetPhysicalAddress(Extension->RequestBuffer);
        WRITE_PORT_ULONG((PULONG)Extension->PortBase, physical.LowPart);
        if (request->Header.Rc != 0) {
            ExReleaseFastMutex(&Extension->RequestLock);
            return STATUS_NOT_SUPPORTED;
        }
        Mode->Width = request->Xres;
        Mode->Height = request->Yres;
        Mode->BitsPerPixel = request->Bpp;
        Mode->Display = 0;
    } else {
        Mode->Width = request2->Xres;
        Mode->Height = request2->Yres;
        Mode->BitsPerPixel = request2->Bpp;
        Mode->Display = request2->Display;
    }
    ExReleaseFastMutex(&Extension->RequestLock);

    if (Mode->Display != 0 ||
        (Mode->Width == 0 && Mode->Height == 0 && Mode->BitsPerPixel == 0))
        return STATUS_NO_MORE_ENTRIES;
    return STATUS_SUCCESS;
}

static NTSTATUS VmmCreateClose(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS VmmDeviceControl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PVMMDEV_DEVICE_EXTENSION extension = DeviceObject->DeviceExtension;
    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS status;

    if (stack->Parameters.DeviceIoControl.IoControlCode != BOXV_IOCTL_QUERY_RESIZE) {
        status = STATUS_INVALID_DEVICE_REQUEST;
    } else if (stack->Parameters.DeviceIoControl.OutputBufferLength <
               sizeof(BOXV_HOST_MODE)) {
        status = STATUS_BUFFER_TOO_SMALL;
    } else {
        status = VmmQueryDisplayChange(extension,
            (BOXV_HOST_MODE *)Irp->AssociatedIrp.SystemBuffer);
        if (NT_SUCCESS(status))
            Irp->IoStatus.Information = sizeof(BOXV_HOST_MODE);
    }

    Irp->IoStatus.Status = status;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return status;
}

static NTSTATUS VmmPnp(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PVMMDEV_DEVICE_EXTENSION extension = DeviceObject->DeviceExtension;
    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS status;

    switch (stack->MinorFunction) {
    case IRP_MN_START_DEVICE:
        status = VmmForwardSynchronously(extension->LowerDevice, Irp);
        if (NT_SUCCESS(status))
            status = VmmStartDevice(extension,
                stack->Parameters.StartDevice.AllocatedResourcesTranslated);
        Irp->IoStatus.Status = status;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return status;

    case IRP_MN_STOP_DEVICE:
    case IRP_MN_SURPRISE_REMOVAL:
        VmmFreeResources(extension);
        IoSkipCurrentIrpStackLocation(Irp);
        return IoCallDriver(extension->LowerDevice, Irp);

    case IRP_MN_REMOVE_DEVICE:
        VmmFreeResources(extension);
        IoDeleteSymbolicLink(&g_SymbolicLink);
        IoSkipCurrentIrpStackLocation(Irp);
        status = IoCallDriver(extension->LowerDevice, Irp);
        IoDetachDevice(extension->LowerDevice);
        IoDeleteDevice(DeviceObject);
        return status;

    default:
        IoSkipCurrentIrpStackLocation(Irp);
        return IoCallDriver(extension->LowerDevice, Irp);
    }
}

static NTSTATUS VmmAddDevice(PDRIVER_OBJECT DriverObject, PDEVICE_OBJECT PhysicalDeviceObject)
{
    PDEVICE_OBJECT deviceObject;
    PVMMDEV_DEVICE_EXTENSION extension;
    NTSTATUS status;

    status = IoCreateDevice(DriverObject, sizeof(VMMDEV_DEVICE_EXTENSION),
                            &g_DeviceName, FILE_DEVICE_UNKNOWN,
                            FILE_DEVICE_SECURE_OPEN, FALSE,
                            &deviceObject);
    if (!NT_SUCCESS(status))
        return status;

    extension = deviceObject->DeviceExtension;
    RtlZeroMemory(extension, sizeof(*extension));
    ExInitializeFastMutex(&extension->RequestLock);

    extension->LowerDevice = IoAttachDeviceToDeviceStack(deviceObject,
                                                          PhysicalDeviceObject);
    if (extension->LowerDevice == NULL) {
        IoDeleteDevice(deviceObject);
        return STATUS_NO_SUCH_DEVICE;
    }

    status = IoCreateSymbolicLink(&g_SymbolicLink, &g_DeviceName);
    if (!NT_SUCCESS(status)) {
        IoDetachDevice(extension->LowerDevice);
        IoDeleteDevice(deviceObject);
        return status;
    }

    deviceObject->Flags |= DO_BUFFERED_IO;
    deviceObject->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

static VOID VmmUnload(PDRIVER_OBJECT DriverObject)
{
    UNREFERENCED_PARAMETER(DriverObject);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    ULONG index;

    UNREFERENCED_PARAMETER(RegistryPath);
    for (index = 0; index <= IRP_MJ_MAXIMUM_FUNCTION; ++index)
        DriverObject->MajorFunction[index] = VmmPassThrough;
    DriverObject->MajorFunction[IRP_MJ_CREATE] = VmmCreateClose;
    DriverObject->MajorFunction[IRP_MJ_CLOSE] = VmmCreateClose;
    DriverObject->MajorFunction[IRP_MJ_CLEANUP] = VmmCreateClose;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = VmmDeviceControl;
    DriverObject->MajorFunction[IRP_MJ_POWER] = VmmPower;
    DriverObject->MajorFunction[IRP_MJ_PNP] = VmmPnp;
    DriverObject->DriverExtension->AddDevice = VmmAddDevice;
    DriverObject->DriverUnload = VmmUnload;
    return STATUS_SUCCESS;
}
