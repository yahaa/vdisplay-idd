#pragma once

#define NOMINMAX
#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <ntstatus.h>
#include <initguid.h>
#include <bugcodes.h>
#include <wudfwdm.h>
#include <wdf.h>
#include <iddcx.h>

#include <dxgi1_5.h>
#include <d3d11_2.h>
#include <avrt.h>
#include <wrl.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>

#include "VDisplayIddIoctl.h"

namespace vdisplay_idd {

struct Direct3DDevice {
    explicit Direct3DDevice(LUID adapterLuid);
    HRESULT Init();

    LUID AdapterLuid;
    Microsoft::WRL::ComPtr<IDXGIFactory5> DxgiFactory;
    Microsoft::WRL::ComPtr<IDXGIAdapter1> Adapter;
    Microsoft::WRL::ComPtr<ID3D11Device> Device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> DeviceContext;
};

class SwapChainProcessor {
public:
    SwapChainProcessor(IDDCX_SWAPCHAIN hSwapChain, std::shared_ptr<Direct3DDevice> device, HANDLE newFrameEvent);
    ~SwapChainProcessor();

    SwapChainProcessor(const SwapChainProcessor&) = delete;
    SwapChainProcessor& operator=(const SwapChainProcessor&) = delete;

private:
    static DWORD CALLBACK RunThread(LPVOID argument);
    void Run();
    void RunCore();

    IDDCX_SWAPCHAIN m_hSwapChain;
    std::shared_ptr<Direct3DDevice> m_Device;
    HANDLE m_hAvailableBufferEvent;
    HANDLE m_hThread = nullptr;
    HANDLE m_hTerminateEvent = nullptr;
};

class IndirectDeviceContext;

class IndirectMonitorContext {
public:
    IndirectMonitorContext(IDDCX_MONITOR monitor, IndirectDeviceContext* deviceCtx);
    ~IndirectMonitorContext();

    void AssignSwapChain(IDDCX_SWAPCHAIN swapChain, LUID renderAdapter, HANDLE newFrameEvent);
    void UnassignSwapChain();
    IndirectDeviceContext* DeviceContext() const { return m_DeviceCtx; }

private:
    IDDCX_MONITOR m_Monitor;
    IndirectDeviceContext* m_DeviceCtx;
    std::mutex m_SwapChainMutex;
    std::unique_ptr<SwapChainProcessor> m_ProcessingThread;
};

class IndirectDeviceContext {
public:
    explicit IndirectDeviceContext(WDFDEVICE wdfDevice);
    ~IndirectDeviceContext();

    void InitAdapter();
    void OnAdapterInitFinished(IDDCX_ADAPTER adapter, const IDARG_IN_ADAPTER_INIT_FINISHED* pInArgs);

    // Called from IOCTL handlers (serialized by m_OpMutex; never holds m_StateMutex across IddCx calls).
    NTSTATUS SetMode(const VDISPLAY_IDD_MODE_REQ& req, WDFFILEOBJECT callerFile, VDISPLAY_IDD_STATUS* outStatus);
    NTSTATUS Unplug(VDISPLAY_IDD_STATUS* outStatus);
    void OnFileCleanup(WDFFILEOBJECT fileObject);
    void GetStatus(VDISPLAY_IDD_STATUS* outStatus);

    // Read by IddCx mode query callbacks (acquires m_StateMutex only).
    void GetRequestedMode(uint32_t& width, uint32_t& height, uint32_t& refreshHz);
    void RecordRenderAdapterLuid(LUID luid);

protected:
    NTSTATUS PlugMonitorLocked(uint32_t width, uint32_t height, uint32_t refreshHz, WDFFILEOBJECT ownerFile);
    NTSTATUS UnplugMonitorLocked();

    WDFDEVICE m_WdfDevice;
    IDDCX_ADAPTER m_Adapter = nullptr;

    // Serializes plug/update/unplug/cleanup operations. Never acquired inside IddCx query/swapchain callbacks.
    std::mutex m_OpMutex;

    // Protects lightweight shared fields read by IddCx callbacks and IOCTL status queries.
    std::mutex m_StateMutex;
    IDDCX_MONITOR m_Monitor = nullptr;
    WDFFILEOBJECT m_OwnerFile = nullptr;
    bool m_AdapterReady = false;
    NTSTATUS m_InitAsyncStatus = STATUS_PENDING;
    NTSTATUS m_InitFinishedStatus = STATUS_PENDING;
    uint32_t m_Width = 0;
    uint32_t m_Height = 0;
    uint32_t m_RefreshHz = 60;
    LUID m_RenderAdapterLuid = {};
};

} // namespace vdisplay_idd

struct IndirectDeviceContextWrapper {
    vdisplay_idd::IndirectDeviceContext* pContext;
    void Cleanup() {
        delete pContext;
        pContext = nullptr;
    }
};

struct IndirectMonitorContextWrapper {
    vdisplay_idd::IndirectMonitorContext* pContext;
    void Cleanup() {
        delete pContext;
        pContext = nullptr;
    }
};

WDF_DECLARE_CONTEXT_TYPE(IndirectDeviceContextWrapper);
WDF_DECLARE_CONTEXT_TYPE(IndirectMonitorContextWrapper);
