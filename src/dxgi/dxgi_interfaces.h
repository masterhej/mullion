#pragma once

#include <dxgi1_6.h>
#include <d3d12.h>
#include "util_d3dkmt.h"
#include "Metal.hpp"
#include "com/com_guid.hpp"
#include <cstdint>

DEFINE_COM_INTERFACE("acdf3ef1-b33a-4cb6-97bd-1c1974827e6d", IMTLDXGIAdapter)
    : public IDXGIAdapter4 {
  virtual WMT::Device STDMETHODCALLTYPE GetMTLDevice() = 0;
  // memory a device keeps for its own reuse (D3D12's pool of released textures, MTLD3D12Device::PoolTexture), by
  // `delta` bytes: allocated still, but free as the application sees it, so not in QueryVideoMemoryInfo's usage
  virtual void STDMETHODCALLTYPE PooledMemory(int64_t delta) {}
};

DEFINE_COM_INTERFACE("6bfa1657-9cb1-471a-a4fb-7cacf8a81207", IMTLDXGIDevice)
    : public IDXGIDevice3 {
  virtual WMT::Device STDMETHODCALLTYPE GetMTLDevice() = 0;
  virtual HRESULT STDMETHODCALLTYPE CreateSwapChain(
      IDXGIFactory1 * pFactory, HWND hWnd, const DXGI_SWAP_CHAIN_DESC1 *pDesc,
      const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pFullscreenDesc,
      IDXGISwapChain1 **ppSwapChain) = 0;
};

DEFINE_COM_INTERFACE("6c030003-460a-4b19-909b-38f97d203e45",
                     IMTLSwapChainFactory)
    : public IUnknown {
  virtual HRESULT STDMETHODCALLTYPE CreateSwapChain(
      IDXGIFactory1 * pFactory, HWND hWnd, const DXGI_SWAP_CHAIN_DESC1 *pDesc,
      const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pFullscreenDesc,
      IDXGISwapChain1 **ppSwapChain) = 0;
  // what the device still holds of swap chains the application has let go is let go, as far as that waits for no one
  // else: a window that had such a chain is free for its next one then
  virtual void STDMETHODCALLTYPE ReleasedSwapChains() {}
};

// fixed-width PODs shared with the device, without an NVAPI SDK or a link from NVAPI to the renderer
inline constexpr uint32_t kMullionReflexFrameCount = 64;

struct MullionReflexSleepMode {
  uint32_t low_latency_mode, low_latency_boost, minimum_interval_us, use_markers_to_optimize;
};

struct MullionReflexSleepStatus {
  uint32_t low_latency_mode, fs_vrr, cpl_vsync_on, sleep_interval_us, use_game_sleep;
};

struct MullionReflexSyncParams {
  uint32_t enable, disable, vblank_interval_us;
  int32_t time_in_queue_us;
  uint32_t time_in_queue_us_target;
};

struct MullionReflexFrameReport {
  uint64_t frame_id, input_sample_time, sim_start_time, sim_end_time;
  uint64_t render_submit_start_time, render_submit_end_time, present_start_time, present_end_time;
  uint64_t driver_start_time, driver_end_time, os_render_queue_start_time, os_render_queue_end_time;
  uint64_t gpu_render_start_time, gpu_render_end_time;
  uint32_t gpu_active_render_time_us, gpu_frame_time_us;
};

DEFINE_COM_INTERFACE("b873d792-5584-4b33-83c9-ebd50f48fd05", IMTLReflexDevice) : public IUnknown {
  virtual HRESULT STDMETHODCALLTYPE GetSleepStatus(MullionReflexSleepStatus * status) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetSleepMode(const MullionReflexSleepMode *mode) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetLatencyMarker(uint64_t frame_id, uint32_t type, uint64_t now_us) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetReflexSync(const MullionReflexSyncParams *params) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetAsyncFrameMarker(
      uint64_t frame_id, uint32_t type, uint64_t present_frame_id, uint64_t now_us
  ) = 0;
  virtual HRESULT STDMETHODCALLTYPE NotifyOutOfBandCommandQueue(ID3D12CommandQueue * queue, uint32_t type) = 0;
  virtual HRESULT STDMETHODCALLTYPE Sleep() = 0;
  virtual HRESULT STDMETHODCALLTYPE GetLatency(MullionReflexFrameReport * reports) = 0;
};

#define MULLION_REFLEX_DEVICE_DEFINED

namespace mullion {
inline uint64_t
ReflexNowUs() {
  constexpr auto microseconds = [](uint64_t qpc, uint64_t frequency) -> uint64_t {
    if (frequency == 0)
      return 0;
    return (qpc / frequency) * 1'000'000 + ((qpc % frequency) * 1'000'000) / frequency;
  };
  static_assert(microseconds(100'000'000'000'123, 10'000'000) == 10'000'000'000'012);
  static_assert(microseconds(1, 0) == 0);
  static const uint64_t frequency = [] {
    LARGE_INTEGER value{};
    QueryPerformanceFrequency(&value);
    return value.QuadPart;
  }();
  LARGE_INTEGER ticks{};
  QueryPerformanceCounter(&ticks);
  return microseconds(ticks.QuadPart, frequency);
}
} // namespace mullion

// Direct3D 11 on 12 shares resources between modules that each have their own objects: only Metal ones cross, with
// what the other module needs to make its own around them
struct MullionMetalResource {
  obj_handle_t texture, buffer;
  // how it was made, and its allocation's flags (TextureAllocationFlag or BufferAllocationFlag)
  WMTTextureInfo texture_info;
  WMTBufferInfo buffer_info;
  uint32_t flags;
};

struct ID3D12Resource;
struct ID3D12CommandQueue;
struct ID3D12Fence;

// what D3D11On12 needs of a Mullion D3D12 device, which another module made: the device and adapter its D3D11 device
// shares, the Metal objects behind its resources, and its queues' and fences' work in terms of a Metal shared event,
// which a D3D11 context signals and waits for (d3d11_on12.cpp)
DEFINE_COM_INTERFACE("14d37310-be0f-4275-a5d0-bbff1e87300a", IMTLD3D11On12Source)
    : public IUnknown {
  virtual WMT::Device STDMETHODCALLTYPE GetMTLDevice() = 0;
  virtual HRESULT STDMETHODCALLTYPE GetAdapter(REFIID riid, void **ppAdapter) = 0;
  // the Metal texture or buffer a resource of this device has, retained (the caller releases it), and the other 0;
  // a buffer's GPU address and CPU mapping (null when the CPU can't see it) come with it. E_INVALIDARG for another
  // device's resource or one without a single Metal object (a reserved resource)
  virtual HRESULT STDMETHODCALLTYPE GetResourceObjects(
      ID3D12Resource *pResource, MullionMetalResource *pInfo
  ) = 0;
  virtual HRESULT STDMETHODCALLTYPE CreateResourceOfMetal(
      const D3D12_RESOURCE_DESC *pDesc, const MullionMetalResource *pInfo, REFIID riid, void **ppResource) = 0;
  // signals `Event` to `Value` once `pFence` reaches `FenceValue`
  virtual HRESULT STDMETHODCALLTYPE
  SignalEventAtFence(ID3D12Fence * pFence, UINT64 FenceValue, WMT::SharedEvent Event, UINT64 Value) = 0;
};

DEFINE_COM_INTERFACE("c9f9c239-56b1-4fe6-b04d-3bf035f409cb", IMTLDXGISwapChain)
    : public IDXGISwapChain4 {
  virtual HRESULT STDMETHODCALLTYPE SetWindowReservation(IUnknown *reservation) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetWindowHook(IUnknown *hook) = 0;
  // Called under the window-hook registry lock; cannot restore a zero public count.
  virtual BOOL STDMETHODCALLTYPE TryAddRef() = 0;
};

static constexpr IID MULLION_NVEXT_GUID = mullion::guid::make_guid("ba0af616-4a43-4259-815c-db3b89829905");

namespace mullion {
enum class VendorExtension {
  None,
  Nvidia,
};

extern VendorExtension g_extension_enabled;
// the vendor extension the configuration asks for, and what it needs of the prefix, once a process at the first
// factory: not in DllMain, which runs before the program has set the environment the configuration reads
void InitializeVendorExtension();
} // namespace mullion
