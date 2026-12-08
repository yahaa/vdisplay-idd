#include "Driver.h"

#include <algorithm>

using namespace Microsoft::WRL;

namespace vdisplay_idd {

namespace {

constexpr uint32_t kMinDim = 320;
constexpr uint32_t kMaxDim = 3840;
constexpr uint32_t kDefaultWidth = 1920;
constexpr uint32_t kDefaultHeight = 1080;
constexpr uint32_t kDefaultRefreshHz = 60;
constexpr uint32_t kConnectorIndex = 0;

uint32_t ClampDim(uint32_t v) {
    if (v < kMinDim) v = kMinDim;
    if (v > kMaxDim) v = kMaxDim;
    return v & ~1u;
}

uint32_t ClampRefresh(uint32_t hz) {
    if (hz < 30 || hz > 120) return kDefaultRefreshHz;
    return hz;
}

void FillSignalInfo(DISPLAYCONFIG_VIDEO_SIGNAL_INFO& mode, DWORD width, DWORD height, DWORD vsync, bool isMonitorMode) {
    mode = {};
    mode.totalSize.cx = mode.activeSize.cx = width;
    mode.totalSize.cy = mode.activeSize.cy = height;
    mode.AdditionalSignalInfo.vSyncFreqDivider = isMonitorMode ? 0 : 1;
    mode.AdditionalSignalInfo.videoStandard = 255;
    mode.vSyncFreq.Numerator = vsync;
    mode.vSyncFreq.Denominator = 1;
    mode.hSyncFreq.Numerator = vsync * height;
    mode.hSyncFreq.Denominator = 1;
    mode.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
    mode.pixelRate = static_cast<UINT64>(vsync) * static_cast<UINT64>(width) * static_cast<UINT64>(height);
}

IDDCX_MONITOR_MODE CreateMonitorMode(DWORD width, DWORD height, DWORD vsync) {
    IDDCX_MONITOR_MODE mode = {};
    mode.Size = sizeof(mode);
    mode.Origin = IDDCX_MONITOR_MODE_ORIGIN_DRIVER;
    FillSignalInfo(mode.MonitorVideoSignalInfo, width, height, vsync, true);
    return mode;
}

IDDCX_TARGET_MODE CreateTargetMode(DWORD width, DWORD height, DWORD vsync) {
    IDDCX_TARGET_MODE mode = {};
    mode.Size = sizeof(mode);
    FillSignalInfo(mode.TargetVideoSignalInfo.targetVideoSignalInfo, width, height, vsync, false);
    return mode;
}

} // namespace

// --- Direct3DDevice ---

Direct3DDevice::Direct3DDevice(LUID adapterLuid) : AdapterLuid(adapterLuid) {}

HRESULT Direct3DDevice::Init() {
    HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&DxgiFactory));
    if (FAILED(hr)) {
        return hr;
    }

    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    hr = DxgiFactory->EnumAdapterByLuid(AdapterLuid, IID_PPV_ARGS(&Adapter));
    if (SUCCEEDED(hr) && Adapter) {
        hr = D3D11CreateDevice(
            Adapter.Get(),
            D3D_DRIVER_TYPE_UNKNOWN,
            nullptr,
            flags,
            nullptr,
            0,
            D3D11_SDK_VERSION,
            &Device,
            nullptr,
            &DeviceContext);
        if (SUCCEEDED(hr)) {
            return S_OK;
        }
    }

    // VM / headless fallback: WARP software D3D11 device still satisfies IddCx swapchain processing.
    return D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_WARP,
        nullptr,
        flags,
        nullptr,
        0,
        D3D11_SDK_VERSION,
        &Device,
        nullptr,
        &DeviceContext);
}

// --- SwapChainProcessor ---

SwapChainProcessor::SwapChainProcessor(
    IDDCX_SWAPCHAIN hSwapChain,
    std::shared_ptr<Direct3DDevice> device,
    HANDLE newFrameEvent)
    : m_hSwapChain(hSwapChain),
      m_Device(std::move(device)),
      m_hAvailableBufferEvent(newFrameEvent) {
    m_hTerminateEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    m_hThread = CreateThread(nullptr, 0, RunThread, this, 0, nullptr);
}

SwapChainProcessor::~SwapChainProcessor() {
    if (m_hTerminateEvent) {
        SetEvent(m_hTerminateEvent);
    }
    if (m_hThread) {
        WaitForSingleObject(m_hThread, INFINITE);
        CloseHandle(m_hThread);
        m_hThread = nullptr;
    }
    if (m_hTerminateEvent) {
        CloseHandle(m_hTerminateEvent);
        m_hTerminateEvent = nullptr;
    }
}

DWORD CALLBACK SwapChainProcessor::RunThread(LPVOID argument) {
    reinterpret_cast<SwapChainProcessor*>(argument)->Run();
    return 0;
}

void SwapChainProcessor::Run() {
    DWORD avTask = 0;
    HANDLE avTaskHandle = AvSetMmThreadCharacteristicsW(L"Distribution", &avTask);
    RunCore();
    if (avTaskHandle) {
        AvRevertMmThreadCharacteristics(avTaskHandle);
    }
    // Note: IddCx destroys the swapchain object automatically on UnassignSwapChain; do NOT
    // delete m_hSwapChain here if unassign is already in progress.
}

void SwapChainProcessor::RunCore() {
    ComPtr<IDXGIDevice> dxgiDevice;
    HRESULT hr = m_Device->Device.As(&dxgiDevice);
    if (FAILED(hr)) {
        return;
    }

    IDARG_IN_SWAPCHAINSETDEVICE setDevice = {};
    setDevice.pDevice = dxgiDevice.Get();
    hr = IddCxSwapChainSetDevice(m_hSwapChain, &setDevice);
    if (FAILED(hr)) {
        return;
    }

    for (;;) {
        ComPtr<IDXGIResource> acquiredBuffer;
        IDARG_OUT_RELEASEANDACQUIREBUFFER buffer = {};
        hr = IddCxSwapChainReleaseAndAcquireBuffer(m_hSwapChain, &buffer);

        if (hr == E_PENDING) {
            HANDLE waitHandles[] = { m_hAvailableBufferEvent, m_hTerminateEvent };
            DWORD waitResult = WaitForMultipleObjects(ARRAYSIZE(waitHandles), waitHandles, FALSE, 16);
            if (waitResult == WAIT_OBJECT_0 || waitResult == WAIT_TIMEOUT) {
                continue;
            }
            break;
        } else if (SUCCEEDED(hr)) {
            acquiredBuffer.Attach(buffer.MetaData.pSurface);
            // Immediately release and acknowledge frames so DWM composites at full frame rate
            // for DXGI Desktop Duplication / Windows.Graphics.Capture consumers.
            acquiredBuffer.Reset();
            hr = IddCxSwapChainFinishedProcessingFrame(m_hSwapChain);
            if (FAILED(hr)) {
                break;
            }
        } else {
            break;
        }
    }
}

// --- IndirectMonitorContext ---

IndirectMonitorContext::IndirectMonitorContext(IDDCX_MONITOR monitor, IndirectDeviceContext* deviceCtx)
    : m_Monitor(monitor), m_DeviceCtx(deviceCtx) {}

IndirectMonitorContext::~IndirectMonitorContext() {
    UnassignSwapChain();
}

void IndirectMonitorContext::AssignSwapChain(IDDCX_SWAPCHAIN swapChain, LUID renderAdapter, HANDLE newFrameEvent) {
    std::lock_guard<std::mutex> lock(m_SwapChainMutex);
    m_ProcessingThread.reset();

    auto device = std::make_shared<Direct3DDevice>(renderAdapter);
    if (FAILED(device->Init())) {
        WdfObjectDelete(swapChain);
        return;
    }
    m_ProcessingThread = std::make_unique<SwapChainProcessor>(swapChain, std::move(device), newFrameEvent);
}

void IndirectMonitorContext::UnassignSwapChain() {
    std::lock_guard<std::mutex> lock(m_SwapChainMutex);
    m_ProcessingThread.reset();
}

// --- IndirectDeviceContext ---

// Fallback pointer for EvtIddCxAdapterInitFinished when IddCx invokes it before
// IddCxAdapterInitAsync returns and attaches our context pointer to AdapterObject.
std::atomic<IndirectDeviceContext*> g_ActiveDeviceContext{ nullptr };

IndirectDeviceContext::IndirectDeviceContext(WDFDEVICE wdfDevice) : m_WdfDevice(wdfDevice) {
    g_ActiveDeviceContext.store(this, std::memory_order_release);
}

IndirectDeviceContext::~IndirectDeviceContext() {
    IndirectDeviceContext* expected = this;
    g_ActiveDeviceContext.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
    std::lock_guard<std::mutex> opLock(m_OpMutex);
    UnplugMonitorLocked();
}

void IndirectDeviceContext::InitAdapter() {
    IDDCX_ADAPTER_CAPS adapterCaps = {};
    adapterCaps.Size = sizeof(adapterCaps);
    adapterCaps.MaxMonitorsSupported = 1;
    adapterCaps.EndPointDiagnostics.Size = sizeof(adapterCaps.EndPointDiagnostics);
    adapterCaps.EndPointDiagnostics.TransmissionType = IDDCX_TRANSMISSION_TYPE_OTHER;
    adapterCaps.EndPointDiagnostics.pEndPointFriendlyName = L"vdisplay-idd Virtual Display Adapter";
    adapterCaps.EndPointDiagnostics.pEndPointManufacturerName = L"vdisplay-idd Contributors";
    adapterCaps.EndPointDiagnostics.pEndPointModelName = L"vdisplay-idd Virtual Display";

    IDDCX_ENDPOINT_VERSION version = {};
    version.Size = sizeof(version);
    version.MajorVer = 1;
    adapterCaps.EndPointDiagnostics.pFirmwareVersion = &version;
    adapterCaps.EndPointDiagnostics.pHardwareVersion = &version;
    adapterCaps.EndPointDiagnostics.GammaSupport = IDDCX_FEATURE_IMPLEMENTATION_NONE;

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, IndirectDeviceContextWrapper);

    IDARG_IN_ADAPTER_INIT adapterInit = {};
    adapterInit.WdfDevice = m_WdfDevice;
    adapterInit.pCaps = &adapterCaps;
    adapterInit.ObjectAttributes = &attr;

    IDARG_OUT_ADAPTER_INIT adapterInitOut = {};
    NTSTATUS status = IddCxAdapterInitAsync(&adapterInit, &adapterInitOut);
    {
        std::lock_guard<std::mutex> lock(m_StateMutex);
        m_InitAsyncStatus = status;
        if (NT_SUCCESS(status)) {
            m_Adapter = adapterInitOut.AdapterObject;
        }
    }
    if (NT_SUCCESS(status)) {
        auto* pContext = WdfObjectGet_IndirectDeviceContextWrapper(adapterInitOut.AdapterObject);
        if (pContext) {
            pContext->pContext = this;
        }
    }
}

void IndirectDeviceContext::OnAdapterInitFinished(IDDCX_ADAPTER adapter, const IDARG_IN_ADAPTER_INIT_FINISHED* pInArgs) {
    std::lock_guard<std::mutex> lock(m_StateMutex);
    if (!m_Adapter && adapter) {
        m_Adapter = adapter;
    }
    m_InitFinishedStatus = pInArgs ? pInArgs->AdapterInitStatus : STATUS_UNSUCCESSFUL;
    if (NT_SUCCESS(m_InitFinishedStatus)) {
        m_AdapterReady = true;
    }
    // Deliberately start with 0 monitors plugged in so no ghost display exists at idle.
}

void IndirectDeviceContext::GetStatus(VDISPLAY_IDD_STATUS* outStatus) {
    if (!outStatus) return;
    std::lock_guard<std::mutex> lock(m_StateMutex);
    outStatus->version = VDISPLAY_IDD_PROTOCOL_VERSION;
    outStatus->plugged = (m_Monitor != nullptr) ? 1u : 0u;
    outStatus->width = (m_Monitor != nullptr) ? m_Width : 0u;
    outStatus->height = (m_Monitor != nullptr) ? m_Height : 0u;
    outStatus->refresh_hz = (m_Monitor != nullptr) ? m_RefreshHz : 0u;
    outStatus->connector_index = kConnectorIndex;
    outStatus->adapter_luid_low = m_RenderAdapterLuid.LowPart;
    outStatus->adapter_luid_high = m_RenderAdapterLuid.HighPart;
}

void IndirectDeviceContext::GetRequestedMode(uint32_t& width, uint32_t& height, uint32_t& refreshHz) {
    std::lock_guard<std::mutex> lock(m_StateMutex);
    width = (m_Width >= kMinDim) ? m_Width : kDefaultWidth;
    height = (m_Height >= kMinDim) ? m_Height : kDefaultHeight;
    refreshHz = ClampRefresh(m_RefreshHz);
}

void IndirectDeviceContext::RecordRenderAdapterLuid(LUID luid) {
    std::lock_guard<std::mutex> lock(m_StateMutex);
    m_RenderAdapterLuid = luid;
}

NTSTATUS IndirectDeviceContext::PlugMonitorLocked(
    uint32_t width,
    uint32_t height,
    uint32_t refreshHz,
    WDFFILEOBJECT ownerFile) {
    if (!m_Adapter) {
        return STATUS_DEVICE_NOT_READY;
    }

    {
        std::lock_guard<std::mutex> lock(m_StateMutex);
        m_Width = width;
        m_Height = height;
        m_RefreshHz = refreshHz;
        m_OwnerFile = ownerFile;
    }

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, IndirectMonitorContextWrapper);

    IDDCX_MONITOR_INFO monitorInfo = {};
    monitorInfo.Size = sizeof(monitorInfo);
    monitorInfo.MonitorType = DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INDIRECT_WIRED;
    monitorInfo.ConnectorIndex = kConnectorIndex;
    // EDID-less monitor: IddCx calls EvtIddCxMonitorGetDefaultDescriptionModes and
    // EvtIddCxMonitorQueryTargetModes to obtain exact custom portrait/landscape modes.
    monitorInfo.MonitorDescription.Size = sizeof(monitorInfo.MonitorDescription);
    monitorInfo.MonitorDescription.Type = IDDCX_MONITOR_DESCRIPTION_TYPE_EDID;
    monitorInfo.MonitorDescription.DataSize = 0;
    monitorInfo.MonitorDescription.pData = nullptr;
    CoCreateGuid(&monitorInfo.MonitorContainerId);

    IDARG_IN_MONITORCREATE monitorCreate = {};
    monitorCreate.ObjectAttributes = &attr;
    monitorCreate.pMonitorInfo = &monitorInfo;

    IDARG_OUT_MONITORCREATE monitorCreateOut = {};
    NTSTATUS status = IddCxMonitorCreate(m_Adapter, &monitorCreate, &monitorCreateOut);
    if (!NT_SUCCESS(status)) {
        std::lock_guard<std::mutex> lock(m_StateMutex);
        m_OwnerFile = nullptr;
        return status;
    }

    IDDCX_MONITOR newMonitor = monitorCreateOut.MonitorObject;
    auto* pMonCtx = WdfObjectGet_IndirectMonitorContextWrapper(newMonitor);
    pMonCtx->pContext = new IndirectMonitorContext(newMonitor, this);

    IDARG_OUT_MONITORARRIVAL arrivalOut = {};
    status = IddCxMonitorArrival(newMonitor, &arrivalOut);
    if (!NT_SUCCESS(status)) {
        pMonCtx->Cleanup();
        WdfObjectDelete(newMonitor);
        std::lock_guard<std::mutex> lock(m_StateMutex);
        m_OwnerFile = nullptr;
        return status;
    }

    {
        std::lock_guard<std::mutex> lock(m_StateMutex);
        m_Monitor = newMonitor;
        m_RenderAdapterLuid = arrivalOut.OsAdapterLuid;
    }
    return STATUS_SUCCESS;
}

NTSTATUS IndirectDeviceContext::UnplugMonitorLocked() {
    IDDCX_MONITOR oldMonitor = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_StateMutex);
        oldMonitor = m_Monitor;
        m_Monitor = nullptr;
        m_OwnerFile = nullptr;
        m_Width = 0;
        m_Height = 0;
    }

    if (!oldMonitor) {
        return STATUS_SUCCESS;
    }

    if (auto* pMonCtx = WdfObjectGet_IndirectMonitorContextWrapper(oldMonitor)) {
        if (pMonCtx->pContext) {
            pMonCtx->pContext->UnassignSwapChain();
        }
    }

    NTSTATUS status = IddCxMonitorDeparture(oldMonitor);
    if (auto* pMonCtx = WdfObjectGet_IndirectMonitorContextWrapper(oldMonitor)) {
        pMonCtx->Cleanup();
    }
    return status;
}

NTSTATUS IndirectDeviceContext::SetMode(
    const VDISPLAY_IDD_MODE_REQ& req,
    WDFFILEOBJECT callerFile,
    VDISPLAY_IDD_STATUS* outStatus) {
    std::lock_guard<std::mutex> opLock(m_OpMutex);

    const uint32_t w = ClampDim(req.width);
    const uint32_t h = ClampDim(req.height);
    const uint32_t hz = ClampRefresh(req.refresh_hz);
    const bool forceReplug = (req.flags & VDISPLAY_IDD_FLAG_FORCE_REPLUG) != 0;
    const bool persist = (req.flags & VDISPLAY_IDD_FLAG_PERSIST) != 0;
    WDFFILEOBJECT desiredOwner = persist ? nullptr : callerFile;

    IDDCX_MONITOR curMonitor = nullptr;
    uint32_t curW = 0, curH = 0, curHz = 0;
    {
        std::lock_guard<std::mutex> lock(m_StateMutex);
        if (!m_Adapter) {
            return NT_SUCCESS(m_InitAsyncStatus) ? STATUS_DEVICE_NOT_READY : m_InitAsyncStatus;
        }
        if (!m_AdapterReady) {
            return NT_SUCCESS(m_InitFinishedStatus) ? STATUS_DEVICE_NOT_READY : m_InitFinishedStatus;
        }
        curMonitor = m_Monitor;
        curW = m_Width;
        curH = m_Height;
        curHz = m_RefreshHz;
    }

    NTSTATUS status = STATUS_SUCCESS;
    if (curMonitor == nullptr) {
        status = PlugMonitorLocked(w, h, hz, desiredOwner);
    } else if (forceReplug) {
        UnplugMonitorLocked();
        Sleep(100);
        status = PlugMonitorLocked(w, h, hz, desiredOwner);
    } else if (curW != w || curH != h || curHz != hz) {
        {
            std::lock_guard<std::mutex> lock(m_StateMutex);
            m_Width = w;
            m_Height = h;
            m_RefreshHz = hz;
            m_OwnerFile = desiredOwner;
        }
        IDDCX_TARGET_MODE targetMode = CreateTargetMode(w, h, hz);
        IDARG_IN_UPDATEMODES update = {};
        update.Reason = IDDCX_UPDATE_REASON_OTHER;
        update.TargetModeCount = 1;
        update.pTargetModes = &targetMode;
        status = IddCxMonitorUpdateModes(curMonitor, &update);
        if (!NT_SUCCESS(status)) {
            // Fallback to clean replug if OS rejects in-place mode update (e.g. aspect flip).
            UnplugMonitorLocked();
            Sleep(100);
            status = PlugMonitorLocked(w, h, hz, desiredOwner);
        }
    } else {
        std::lock_guard<std::mutex> lock(m_StateMutex);
        m_OwnerFile = desiredOwner;
    }

    if (outStatus) {
        GetStatus(outStatus);
    }
    return status;
}

NTSTATUS IndirectDeviceContext::Unplug(VDISPLAY_IDD_STATUS* outStatus) {
    std::lock_guard<std::mutex> opLock(m_OpMutex);
    NTSTATUS status = UnplugMonitorLocked();
    if (outStatus) {
        GetStatus(outStatus);
    }
    return status;
}

void IndirectDeviceContext::OnFileCleanup(WDFFILEOBJECT fileObject) {
    if (!fileObject) return;
    bool isOwner = false;
    {
        std::lock_guard<std::mutex> lock(m_StateMutex);
        isOwner = (m_OwnerFile != nullptr && m_OwnerFile == fileObject);
    }
    if (!isOwner) return;

    std::lock_guard<std::mutex> opLock(m_OpMutex);
    {
        std::lock_guard<std::mutex> lock(m_StateMutex);
        if (m_OwnerFile != fileObject) {
            return;
        }
    }
    UnplugMonitorLocked();
}

} // namespace vdisplay_idd

// --- WDF / IddCx C Callbacks ---

extern "C" {

EVT_WDF_DRIVER_DEVICE_ADD VDisplayIddDeviceAdd;
EVT_WDF_DEVICE_D0_ENTRY VDisplayIddDeviceD0Entry;
EVT_WDF_FILE_CLEANUP VDisplayIddFileCleanup;

EVT_IDD_CX_DEVICE_IO_CONTROL VDisplayIddDeviceIoControl;
EVT_IDD_CX_ADAPTER_INIT_FINISHED VDisplayIddAdapterInitFinished;
EVT_IDD_CX_ADAPTER_COMMIT_MODES VDisplayIddAdapterCommitModes;
EVT_IDD_CX_PARSE_MONITOR_DESCRIPTION VDisplayIddParseMonitorDescription;
EVT_IDD_CX_MONITOR_GET_DEFAULT_DESCRIPTION_MODES VDisplayIddMonitorGetDefaultDescriptionModes;
EVT_IDD_CX_MONITOR_QUERY_TARGET_MODES VDisplayIddMonitorQueryTargetModes;
EVT_IDD_CX_MONITOR_ASSIGN_SWAPCHAIN VDisplayIddMonitorAssignSwapChain;
EVT_IDD_CX_MONITOR_UNASSIGN_SWAPCHAIN VDisplayIddMonitorUnassignSwapChain;

NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT pDriverObject, _In_ PUNICODE_STRING pRegistryPath) {
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, VDisplayIddDeviceAdd);
    return WdfDriverCreate(pDriverObject, pRegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}

NTSTATUS VDisplayIddDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT pDeviceInit) {
    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS pnpPowerCallbacks;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpPowerCallbacks);
    pnpPowerCallbacks.EvtDeviceD0Entry = VDisplayIddDeviceD0Entry;
    WdfDeviceInitSetPnpPowerEventCallbacks(pDeviceInit, &pnpPowerCallbacks);

    IDD_CX_CLIENT_CONFIG iddConfig;
    IDD_CX_CLIENT_CONFIG_INIT(&iddConfig);
    iddConfig.EvtIddCxDeviceIoControl = VDisplayIddDeviceIoControl;
    iddConfig.EvtIddCxAdapterInitFinished = VDisplayIddAdapterInitFinished;
    iddConfig.EvtIddCxParseMonitorDescription = VDisplayIddParseMonitorDescription;
    iddConfig.EvtIddCxMonitorGetDefaultDescriptionModes = VDisplayIddMonitorGetDefaultDescriptionModes;
    iddConfig.EvtIddCxMonitorQueryTargetModes = VDisplayIddMonitorQueryTargetModes;
    iddConfig.EvtIddCxAdapterCommitModes = VDisplayIddAdapterCommitModes;
    iddConfig.EvtIddCxMonitorAssignSwapChain = VDisplayIddMonitorAssignSwapChain;
    iddConfig.EvtIddCxMonitorUnassignSwapChain = VDisplayIddMonitorUnassignSwapChain;

    NTSTATUS status = IddCxDeviceInitConfig(pDeviceInit, &iddConfig);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_FILEOBJECT_CONFIG fileConfig;
    WDF_FILEOBJECT_CONFIG_INIT(&fileConfig, WDF_NO_EVENT_CALLBACK, WDF_NO_EVENT_CALLBACK, VDisplayIddFileCleanup);
    WdfDeviceInitSetFileObjectConfig(pDeviceInit, &fileConfig, WDF_NO_OBJECT_ATTRIBUTES);

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, IndirectDeviceContextWrapper);
    attr.EvtCleanupCallback = [](WDFOBJECT object) {
        auto* pContext = WdfObjectGet_IndirectDeviceContextWrapper(object);
        if (pContext) {
            pContext->Cleanup();
        }
    };

    WDFDEVICE device = nullptr;
    status = WdfDeviceCreate(&pDeviceInit, &attr, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = IddCxDeviceInitialize(device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    auto* pContext = WdfObjectGet_IndirectDeviceContextWrapper(device);
    pContext->pContext = new vdisplay_idd::IndirectDeviceContext(device);

    status = WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_VDISPLAY_IDD, nullptr);
    return status;
}

NTSTATUS VDisplayIddDeviceD0Entry(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE PreviousState) {
    UNREFERENCED_PARAMETER(PreviousState);
    auto* pContext = WdfObjectGet_IndirectDeviceContextWrapper(Device);
    if (pContext && pContext->pContext) {
        pContext->pContext->InitAdapter();
    }
    return STATUS_SUCCESS;
}

VOID VDisplayIddFileCleanup(_In_ WDFFILEOBJECT FileObject) {
    WDFDEVICE device = WdfFileObjectGetDevice(FileObject);
    if (!device) return;
    auto* pContext = WdfObjectGet_IndirectDeviceContextWrapper(device);
    if (pContext && pContext->pContext) {
        pContext->pContext->OnFileCleanup(FileObject);
    }
}

VOID VDisplayIddDeviceIoControl(
    _In_ WDFDEVICE Device,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode) {
    auto* pWrapper = WdfObjectGet_IndirectDeviceContextWrapper(Device);
    if (!pWrapper || !pWrapper->pContext) {
        WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
        return;
    }
    auto* ctx = pWrapper->pContext;

    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    size_t bytesReturned = 0;

    switch (IoControlCode) {
    case IOCTL_VDISPLAY_IDD_PING: {
        VDISPLAY_IDD_STATUS* outBuf = nullptr;
        if (OutputBufferLength < sizeof(VDISPLAY_IDD_STATUS)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(VDISPLAY_IDD_STATUS), reinterpret_cast<PVOID*>(&outBuf), nullptr);
        if (NT_SUCCESS(status)) {
            ctx->GetStatus(outBuf);
            bytesReturned = sizeof(VDISPLAY_IDD_STATUS);
        }
        break;
    }
    case IOCTL_VDISPLAY_IDD_SET_MODE: {
        VDISPLAY_IDD_MODE_REQ* inBuf = nullptr;
        if (InputBufferLength < sizeof(VDISPLAY_IDD_MODE_REQ)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(VDISPLAY_IDD_MODE_REQ), reinterpret_cast<PVOID*>(&inBuf), nullptr);
        if (!NT_SUCCESS(status)) {
            break;
        }
        VDISPLAY_IDD_STATUS st = {};
        status = ctx->SetMode(*inBuf, WdfRequestGetFileObject(Request), &st);
        if (NT_SUCCESS(status) && OutputBufferLength >= sizeof(VDISPLAY_IDD_STATUS)) {
            VDISPLAY_IDD_STATUS* outBuf = nullptr;
            if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request, sizeof(VDISPLAY_IDD_STATUS), reinterpret_cast<PVOID*>(&outBuf), nullptr))) {
                *outBuf = st;
                bytesReturned = sizeof(VDISPLAY_IDD_STATUS);
            }
        }
        break;
    }
    case IOCTL_VDISPLAY_IDD_UNPLUG: {
        VDISPLAY_IDD_STATUS st = {};
        status = ctx->Unplug(&st);
        if (NT_SUCCESS(status) && OutputBufferLength >= sizeof(VDISPLAY_IDD_STATUS)) {
            VDISPLAY_IDD_STATUS* outBuf = nullptr;
            if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request, sizeof(VDISPLAY_IDD_STATUS), reinterpret_cast<PVOID*>(&outBuf), nullptr))) {
                *outBuf = st;
                bytesReturned = sizeof(VDISPLAY_IDD_STATUS);
            }
        }
        break;
    }
    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfRequestCompleteWithInformation(Request, status, bytesReturned);
}

NTSTATUS VDisplayIddAdapterInitFinished(
    _In_ IDDCX_ADAPTER AdapterObject,
    _In_ const IDARG_IN_ADAPTER_INIT_FINISHED* pInArgs) {
    auto* pWrap = WdfObjectGet_IndirectDeviceContextWrapper(AdapterObject);
    vdisplay_idd::IndirectDeviceContext* ctx = (pWrap && pWrap->pContext)
        ? pWrap->pContext
        : vdisplay_idd::g_ActiveDeviceContext.load(std::memory_order_acquire);
    if (ctx) {
        if (pWrap && !pWrap->pContext) {
            pWrap->pContext = ctx;
        }
        ctx->OnAdapterInitFinished(AdapterObject, pInArgs);
    }
    return STATUS_SUCCESS;
}

NTSTATUS VDisplayIddAdapterCommitModes(
    _In_ IDDCX_ADAPTER AdapterObject,
    _In_ const IDARG_IN_COMMITMODES* pInArgs) {
    UNREFERENCED_PARAMETER(AdapterObject);
    UNREFERENCED_PARAMETER(pInArgs);
    return STATUS_SUCCESS;
}

NTSTATUS VDisplayIddParseMonitorDescription(
    _In_ const IDARG_IN_PARSEMONITORDESCRIPTION* pInArgs,
    _Out_ IDARG_OUT_PARSEMONITORDESCRIPTION* pOutArgs) {
    // EDID-less monitor path uses EvtIddCxMonitorGetDefaultDescriptionModes; still provide a valid fallback.
    pOutArgs->MonitorModeBufferOutputCount = 1;
    if (pInArgs->MonitorModeBufferInputCount < 1) {
        return (pInArgs->MonitorModeBufferInputCount == 0) ? STATUS_SUCCESS : STATUS_BUFFER_TOO_SMALL;
    }
    pInArgs->pMonitorModes[0] = vdisplay_idd::CreateMonitorMode(1920, 1080, 60);
    pOutArgs->PreferredMonitorModeIdx = 0;
    return STATUS_SUCCESS;
}

NTSTATUS VDisplayIddMonitorGetDefaultDescriptionModes(
    _In_ IDDCX_MONITOR MonitorObject,
    _In_ const IDARG_IN_GETDEFAULTDESCRIPTIONMODES* pInArgs,
    _Out_ IDARG_OUT_GETDEFAULTDESCRIPTIONMODES* pOutArgs) {
    uint32_t w = 1920, h = 1080, hz = 60;
    if (auto* pMon = WdfObjectGet_IndirectMonitorContextWrapper(MonitorObject)) {
        if (pMon->pContext && pMon->pContext->DeviceContext()) {
            pMon->pContext->DeviceContext()->GetRequestedMode(w, h, hz);
        }
    }

    pOutArgs->DefaultMonitorModeBufferOutputCount = 1;
    pOutArgs->PreferredMonitorModeIdx = 0;
    if (pInArgs->DefaultMonitorModeBufferInputCount == 0) {
        return STATUS_SUCCESS;
    }
    if (pInArgs->DefaultMonitorModeBufferInputCount < 1) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    pInArgs->pDefaultMonitorModes[0] = vdisplay_idd::CreateMonitorMode(w, h, hz);
    return STATUS_SUCCESS;
}

NTSTATUS VDisplayIddMonitorQueryTargetModes(
    _In_ IDDCX_MONITOR MonitorObject,
    _In_ const IDARG_IN_QUERYTARGETMODES* pInArgs,
    _Out_ IDARG_OUT_QUERYTARGETMODES* pOutArgs) {
    uint32_t w = 1920, h = 1080, hz = 60;
    if (auto* pMon = WdfObjectGet_IndirectMonitorContextWrapper(MonitorObject)) {
        if (pMon->pContext && pMon->pContext->DeviceContext()) {
            pMon->pContext->DeviceContext()->GetRequestedMode(w, h, hz);
        }
    }

    pOutArgs->TargetModeBufferOutputCount = 1;
    if (pInArgs->TargetModeBufferInputCount == 0) {
        return STATUS_SUCCESS;
    }
    if (pInArgs->TargetModeBufferInputCount < 1) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    pInArgs->pTargetModes[0] = vdisplay_idd::CreateTargetMode(w, h, hz);
    return STATUS_SUCCESS;
}

NTSTATUS VDisplayIddMonitorAssignSwapChain(
    _In_ IDDCX_MONITOR MonitorObject,
    _In_ const IDARG_IN_SETSWAPCHAIN* pInArgs) {
    auto* pContext = WdfObjectGet_IndirectMonitorContextWrapper(MonitorObject);
    if (pContext && pContext->pContext) {
        if (auto* devCtx = pContext->pContext->DeviceContext()) {
            devCtx->RecordRenderAdapterLuid(pInArgs->RenderAdapterLuid);
        }
        pContext->pContext->AssignSwapChain(
            pInArgs->hSwapChain,
            pInArgs->RenderAdapterLuid,
            pInArgs->hNextSurfaceAvailable);
    }
    return STATUS_SUCCESS;
}

NTSTATUS VDisplayIddMonitorUnassignSwapChain(_In_ IDDCX_MONITOR MonitorObject) {
    auto* pContext = WdfObjectGet_IndirectMonitorContextWrapper(MonitorObject);
    if (pContext && pContext->pContext) {
        pContext->pContext->UnassignSwapChain();
    }
    return STATUS_SUCCESS;
}

} // extern "C"
