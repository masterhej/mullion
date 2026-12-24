// NVAPI Reflex V1, nvapi.h, NvAPI_D3D_GetLatency and NV_LATENCY_RESULT_PARAMS::frameReport. no reports until
// 64 frames complete, then the most recent 64 in order. on both flip swap chains the markers belong to the game
// frame, and the GPU times measure its commands. Frame Generation has its own markers and queue.
// https://github.com/NVIDIA/nvapi/blob/main/nvapi.h
// SPDX-License-Identifier: LGPL-2.1-or-later
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstring>
#include <iterator>
#include <utility>
#define __NVAPI_EMPTY_SAL
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunknown-attributes"
#include "nvapi.h"
#pragma clang diagnostic pop
#include "nvapi_interface.h"
#undef __NVAPI_EMPTY_SAL
#include "../trace.hpp"

using Microsoft::WRL::ComPtr;

template <typename F>
static F
function(FARPROC query, const char *name) {
  for (auto &entry : nvapi_interface_table)
    if (!std::strcmp(entry.func, name))
      return (F)((void *(__cdecl *)(NvU32))query)(entry.id);
  return nullptr;
}

struct Api {
  FARPROC query;
  decltype(&NvAPI_D3D_GetSleepStatus) status = function<decltype(status)>(query, "NvAPI_D3D_GetSleepStatus");
  decltype(&NvAPI_D3D_SetSleepMode) mode = function<decltype(mode)>(query, "NvAPI_D3D_SetSleepMode");
  decltype(&NvAPI_D3D_Sleep) sleep = function<decltype(sleep)>(query, "NvAPI_D3D_Sleep");
  decltype(&NvAPI_D3D_SetReflexSync) sync = function<decltype(sync)>(query, "NvAPI_D3D_SetReflexSync");
  decltype(&NvAPI_D3D_SetLatencyMarker) marker = function<decltype(marker)>(query, "NvAPI_D3D_SetLatencyMarker");
  decltype(&NvAPI_D3D_GetLatency) latency = function<decltype(latency)>(query, "NvAPI_D3D_GetLatency");
  decltype(&NvAPI_D3D12_SetAsyncFrameMarker) async =
      function<decltype(async)>(query, "NvAPI_D3D12_SetAsyncFrameMarker");
  decltype(&NvAPI_D3D12_NotifyOutOfBandCommandQueue) notify =
      function<decltype(notify)>(query, "NvAPI_D3D12_NotifyOutOfBandCommandQueue");
};

template <typename F, typename Device, typename Params>
static void
validate(const char *name, F call, Device *device, Params &params, NvU32 version) {
  params.version = version + 1;
  expect(call(device, &params) == NVAPI_INCOMPATIBLE_STRUCT_VERSION, "%s accepted another version", name);
  params.version = version;
  expect(call(nullptr, &params) == NVAPI_INVALID_ARGUMENT, "%s accepted a null device", name);
  expect(call(device, nullptr) == NVAPI_INVALID_ARGUMENT, "%s accepted null parameters", name);
}

static void
settings(const Api &api, IUnknown *device, ID3D12CommandQueue *other) {
  step("Reflex parameter validation and sleep status");
  NV_GET_SLEEP_STATUS_PARAMS status{};
  NV_SET_SLEEP_MODE_PARAMS mode{};
  NV_SET_REFLEX_SYNC_PARAMS sync{};
  NV_LATENCY_RESULT_PARAMS results{};
  NV_LATENCY_MARKER_PARAMS marker{};
  validate("GetSleepStatus", api.status, device, status, NV_GET_SLEEP_STATUS_PARAMS_VER1);
  validate("SetSleepMode", api.mode, device, mode, NV_SET_SLEEP_MODE_PARAMS_VER1);
  validate("SetReflexSync", api.sync, device, sync, NV_SET_REFLEX_SYNC_PARAMS_VER1);
  validate("GetLatency", api.latency, device, results, NV_LATENCY_RESULT_PARAMS_VER1);
  validate("SetLatencyMarker", api.marker, device, marker, NV_LATENCY_MARKER_PARAMS_VER1);
  expect(api.sleep(nullptr) == NVAPI_INVALID_ARGUMENT, "Sleep accepted a null device");

  mode.bLowLatencyMode = true;
  mode.bLowLatencyBoost = true;
  mode.minimumIntervalUs = 8333;
  expect(api.mode(device, &mode) == NVAPI_OK, "SetSleepMode failed");
  expect(
      api.status(device, &status) == NVAPI_OK && status.bLowLatencyMode && !status.bUseGameSleep &&
          status.sleepIntervalUs == 8333,
      "wrong status before Sleep"
  );
  expect(api.sleep(device) == NVAPI_OK, "Sleep failed");
  expect(
      api.status(device, &status) == NVAPI_OK && status.bLowLatencyMode && status.bUseGameSleep &&
          status.sleepIntervalUs == 8333,
      "wrong status after Sleep"
  );
  sync.bEnable = 1;
  sync.vblankIntervalUs = 16667;
  sync.timeInQueueUs = -100;
  sync.timeInQueueUsTarget = 2000;
  expect(api.sync(device, &sync) == NVAPI_OK, "SetReflexSync failed");
  if (other) {
    NV_ASYNC_FRAME_MARKER_PARAMS async{};
    validate("SetAsyncFrameMarker", api.async, other, async, NV_ASYNC_FRAME_MARKER_PARAMS_VER1);
    expect(api.notify(nullptr, OUT_OF_BAND_RENDER_PRESENT) == NVAPI_INVALID_ARGUMENT, "accepted null queue");
    expect(api.notify(other, OUT_OF_BAND_RENDER_PRESENT) == NVAPI_OK, "NotifyOutOfBandCommandQueue failed");
  }
}

static constexpr unsigned frames = 72;

static void
reports(const Api &api, IUnknown *device, bool full) {
  NV_LATENCY_RESULT_PARAMS results{};
  results.version = NV_LATENCY_RESULT_PARAMS_VER1;
  auto &rows = results.frameReport;
  // a Metal 4 queue's fence can signal before its commit feedback arrives
  auto deadline = GetTickCount64() + 5000;
  for (;;) {
    std::memset(rows, 0xcc, sizeof(rows));
    if (!expect(api.latency(device, &results) == NVAPI_OK, "GetLatency failed"))
      return;
    if (!full) {
      NV_LATENCY_RESULT_PARAMS zero{};
      expect(!std::memcmp(rows, zero.frameReport, sizeof(rows)), "partial history exposed");
      return;
    }
    if (std::any_of(std::begin(rows), std::end(rows), [](const auto &row) { return row.frameID == frames; }))
      break;
    if (!expect(
            GetTickCount64() < deadline, "missing last frame, newest is %llu", (unsigned long long)rows[63].frameID
        ))
      return;
    Sleep(1);
  }

  expect(rows[63].frameID > rows[0].frameID, "newest frame is not last");
  for (unsigned i = 0; i < 64; ++i) {
    auto &r = rows[i];
    expect(r.frameID == frames - 63 + i, "index %u has frame %llu", i, (unsigned long long)r.frameID);
    expect(
        r.simStartTime && r.simStartTime <= r.inputSampleTime && r.inputSampleTime <= r.simEndTime &&
            r.simEndTime <= r.renderSubmitStartTime && r.renderSubmitStartTime <= r.renderSubmitEndTime &&
            r.renderSubmitEndTime <= r.presentStartTime && r.presentStartTime <= r.driverStartTime &&
            r.driverStartTime <= r.driverEndTime && r.driverEndTime <= r.presentEndTime,
        "index %u has missing or unordered CPU times", i
    );
    expect(r.osRenderQueueStartTime && r.osRenderQueueStartTime <= r.osRenderQueueEndTime, "index %u queue times", i);
    expect(
        r.gpuRenderStartTime && r.gpuRenderEndTime > r.gpuRenderStartTime && r.gpuActiveRenderTimeUs &&
            r.gpuActiveRenderTimeUs <= r.gpuRenderEndTime - r.gpuRenderStartTime,
        "index %u GPU start %llu end %llu active %u", i, (unsigned long long)r.gpuRenderStartTime,
        (unsigned long long)r.gpuRenderEndTime, r.gpuActiveRenderTimeUs
    );
    if (i)
      expect(
          r.gpuRenderEndTime > rows[i - 1].gpuRenderEndTime &&
              r.gpuFrameTimeUs == r.gpuRenderEndTime - rows[i - 1].gpuRenderEndTime,
          "index %u GPU frame time %u", i, r.gpuFrameTimeUs
      );
  }
}

static void
foreignDevice(const Api &api) {
  step("foreign IUnknown accepts Reflex hints and reports no history");
  struct Foreign final : IUnknown {
    ULONG refs = 1;

    HRESULT STDMETHODCALLTYPE
    QueryInterface(REFIID iid, void **out) override {
      if (!out)
        return E_POINTER;
      *out = nullptr;
      if (iid != __uuidof(IUnknown))
        return E_NOINTERFACE;
      *out = static_cast<IUnknown *>(this);
      AddRef();
      return S_OK;
    }

    ULONG STDMETHODCALLTYPE
    AddRef() override {
      return ++refs;
    }

    ULONG STDMETHODCALLTYPE
    Release() override {
      return --refs;
    }
  } device;

  NV_SET_SLEEP_MODE_PARAMS mode{};
  mode.version = NV_SET_SLEEP_MODE_PARAMS_VER1;
  mode.bLowLatencyMode = true;
  mode.minimumIntervalUs = 8333;
  expect(api.mode(&device, &mode) == NVAPI_OK, "foreign SetSleepMode failed");
  expect(api.sleep(&device) == NVAPI_OK, "foreign Sleep failed");
  NV_SET_REFLEX_SYNC_PARAMS sync{};
  sync.version = NV_SET_REFLEX_SYNC_PARAMS_VER1;
  sync.bEnable = 1;
  expect(api.sync(&device, &sync) == NVAPI_OK, "foreign SetReflexSync failed");
  NV_LATENCY_MARKER_PARAMS marker{};
  marker.version = NV_LATENCY_MARKER_PARAMS_VER1;
  marker.markerType = SIMULATION_START;
  marker.frameID = 1;
  expect(api.marker(&device, &marker) == NVAPI_OK, "foreign SetLatencyMarker failed");
  NV_GET_SLEEP_STATUS_PARAMS status{};
  status.version = NV_GET_SLEEP_STATUS_PARAMS_VER1;
  status.bLowLatencyMode = status.bUseGameSleep = status.bFsVrr = status.bCplVsyncOn = true;
  status.sleepIntervalUs = 1;
  expect(
      api.status(&device, &status) == NVAPI_OK && !status.bLowLatencyMode && !status.bUseGameSleep && !status.bFsVrr &&
          !status.bCplVsyncOn && !status.sleepIntervalUs,
      "foreign device returned sleep state"
  );
  reports(api, &device, false);
  expect(device.refs == 1, "foreign device reference count changed");
}

static bool
ok(HRESULT hr, const char *what) {
  return expect(SUCCEEDED(hr), "%s failed with %#lx", what, (unsigned long)hr);
}

static bool
swapChain(IUnknown *source, HWND window, IDXGISwapChain3 **out) {
  ComPtr<IDXGIFactory2> factory;
  ComPtr<IDXGISwapChain1> chain;
  DXGI_SWAP_CHAIN_DESC1 desc{};
  desc.Width = 640;
  desc.Height = 480;
  desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  desc.SampleDesc.Count = 1;
  desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  desc.BufferCount = 2;
  desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  return ok(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "factory") &&
         ok(window ? factory->CreateSwapChainForHwnd(source, window, &desc, nullptr, nullptr, &chain)
                   : factory->CreateSwapChainForComposition(source, &desc, nullptr, &chain),
            "flip swap chain") &&
         ok(chain->QueryInterface(IID_PPV_ARGS(out)), "IDXGISwapChain3");
}

template <typename Clear, typename Drain>
static void
render(const Api &api, IUnknown *device, IDXGISwapChain3 *chain, ID3D12CommandQueue *other, Clear clear, Drain drain) {
  settings(api, device, other);
  reports(api, device, false);
  ComPtr<IDXGISwapChain3> generated;
  if (other && !swapChain(other, nullptr, &generated))
    return;
  step("clear and present %u frames on D3D%u", frames, other ? 12u : 11u);
  for (unsigned id = 1; id <= frames; ++id) {
    auto mark = [&](NV_LATENCY_MARKER_TYPE type) {
      NV_LATENCY_MARKER_PARAMS marker{};
      marker.version = NV_LATENCY_MARKER_PARAMS_VER1;
      marker.frameID = id;
      marker.markerType = type;
      expect(api.marker(device, &marker) == NVAPI_OK, "frame %u marker %u", id, unsigned(type));
    };
    mark(SIMULATION_START);
    mark(INPUT_SAMPLE);
    mark(SIMULATION_END);
    mark(RENDERSUBMIT_START);
    const float color[] = {float(id) / frames, 0.2f, 0.5f, 1.0f};
    if (!clear(chain, color))
      return;
    mark(RENDERSUBMIT_END);
    mark(PRESENT_START);
    if (other) {
      if (id % 10 == 0) {
        mark(OUT_OF_BAND_RENDERSUBMIT_START);
        if (!clear(generated.Get(), color))
          return;
        mark(OUT_OF_BAND_RENDERSUBMIT_END);
      }
      NV_ASYNC_FRAME_MARKER_PARAMS async{};
      async.version = NV_ASYNC_FRAME_MARKER_PARAMS_VER1;
      async.frameID = 10000 + id;
      async.presentFrameID = id;
      async.markerType = PRESENT_START;
      expect(api.async(other, &async) == NVAPI_OK, "async marker on frame %u", id);
      mark(OUT_OF_BAND_PRESENT_START);
      if (id % 10 == 0 && !ok(generated->Present(0, 0), "out-of-band Present"))
        return;
    }
    if (!ok(chain->Present(0, 0), "Present"))
      return;
    mark(PRESENT_END);
    if (other)
      mark(OUT_OF_BAND_PRESENT_END);
    if (id == 63 || id == frames) {
      if (!drain())
        return;
      reports(api, device, id == frames);
    }
  }
  NV_SET_REFLEX_SYNC_PARAMS sync{};
  sync.version = NV_SET_REFLEX_SYNC_PARAMS_VER1;
  sync.bDisable = 1;
  expect(api.sync(device, &sync) == NVAPI_OK, "disabling Reflex Sync failed");
}

static void
d3d11(const Api &api, HWND window) {
  step("D3D11 device and flip swap chain");
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  ComPtr<IDXGISwapChain3> chain;
  ComPtr<ID3D11Texture2D> buffer;
  ComPtr<ID3D11RenderTargetView> target;
  ComPtr<ID3D11Query> event;
  D3D11_QUERY_DESC desc{D3D11_QUERY_EVENT, 0};
  if (!ok(D3D11CreateDevice(
              nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context
          ),
          "D3D11CreateDevice") ||
      !swapChain(device.Get(), window, &chain) || !ok(chain->GetBuffer(0, IID_PPV_ARGS(&buffer)), "GetBuffer") ||
      !ok(device->CreateRenderTargetView(buffer.Get(), nullptr, &target), "RTV") ||
      !ok(device->CreateQuery(&desc, &event), "event query"))
    return;
  auto clear = [&](IDXGISwapChain3 *, const float *color) {
    context->ClearRenderTargetView(target.Get(), color);
    return true;
  };
  auto drain = [&] {
    context->End(event.Get());
    context->Flush();
    auto deadline = GetTickCount64() + 10000;
    HRESULT hr;
    while ((hr = context->GetData(event.Get(), nullptr, 0, 0)) == S_FALSE && GetTickCount64() < deadline)
      Sleep(1);
    return expect(hr == S_OK, "D3D11 event returned %#lx", (unsigned long)hr);
  };
  render(api, device.Get(), chain.Get(), nullptr, clear, drain);
}

static void
d3d12(const Api &api, HWND window) {
  step("D3D12 device, game and Frame Generation queues");
  ComPtr<ID3D12Device> device;
  ComPtr<ID3D12CommandQueue> queue, other;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  ComPtr<ID3D12Fence> fence;
  ComPtr<ID3D12DescriptorHeap> heap;
  ComPtr<IDXGISwapChain3> chain;
  D3D12_COMMAND_QUEUE_DESC desc{};
  desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
  D3D12_DESCRIPTOR_HEAP_DESC views{};
  views.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
  views.NumDescriptors = 1;
  if (!ok(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), "D3D12CreateDevice") ||
      !ok(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)), "game queue") ||
      !ok(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&other)), "Frame Generation queue") ||
      !swapChain(queue.Get(), window, &chain) ||
      !ok(device->CreateCommandAllocator(desc.Type, IID_PPV_ARGS(&allocator)), "allocator") ||
      !ok(device->CreateCommandList(0, desc.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list)), "command list") ||
      !ok(list->Close(), "initial Close") ||
      !ok(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence") ||
      !ok(device->CreateDescriptorHeap(&views, IID_PPV_ARGS(&heap)), "RTV heap"))
    return;

  HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!expect(event, "fence event creation failed"))
    return;
  UINT64 value = 0;
  auto wait = [&](ID3D12CommandQueue *source) {
    ++value;
    return ok(source->Signal(fence.Get(), value), "Signal") &&
           ok(fence->SetEventOnCompletion(value, event), "SetEventOnCompletion") &&
           expect(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0, "D3D12 fence timed out");
  };
  // the two queues reuse the allocator, list and RTV descriptor only after both are idle
  auto drain = [&] { return wait(queue.Get()) && wait(other.Get()); };
  auto clear = [&](IDXGISwapChain3 *target, const float *color) {
    ComPtr<ID3D12Resource> buffer;
    if (!drain() || !ok(allocator->Reset(), "allocator Reset") || !ok(list->Reset(allocator.Get(), nullptr), "Reset") ||
        !ok(target->GetBuffer(target->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&buffer)), "GetBuffer"))
      return false;
    auto handle = heap->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(buffer.Get(), nullptr, handle);
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {
        buffer.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_PRESENT,
        D3D12_RESOURCE_STATE_RENDER_TARGET
    };
    list->ResourceBarrier(1, &barrier);
    list->ClearRenderTargetView(handle, color, 0, nullptr);
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    list->ResourceBarrier(1, &barrier);
    if (!ok(list->Close(), "Close"))
      return false;
    ID3D12CommandList *lists[] = {list.Get()};
    if (target == chain.Get())
      queue->ExecuteCommandLists(1, lists);
    else
      other->ExecuteCommandLists(1, lists);
    return true;
  };
  render(api, device.Get(), chain.Get(), other.Get(), clear, drain);

  // close a second queue behind an unsignalled wait so its present is cancelled without stalling the primary swap chain
  step("D3D12 cancelled present behind unsignalled wait");
  ComPtr<ID3D12Fence> unsignalled;
  {
    ComPtr<ID3D12CommandQueue> stalled_queue;
    ComPtr<IDXGISwapChain3> stalled_chain;
    if (ok(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&stalled_queue)), "stalled queue") &&
        swapChain(stalled_queue.Get(), nullptr, &stalled_chain) &&
        ok(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&unsignalled)), "unsignalled fence") &&
        ok(stalled_queue->Wait(unsignalled.Get(), 1), "Wait on unsignalled fence")) {
      NV_LATENCY_MARKER_PARAMS marker{};
      marker.version = NV_LATENCY_MARKER_PARAMS_VER1;
      marker.frameID = 99001;
      marker.markerType = PRESENT_START;
      expect(api.marker(device.Get(), &marker) == NVAPI_OK, "cancelled present marker");
      expect(ok(stalled_chain->Present(0, 0), "stalled Present"), "stalled Present failed");
    }
    // unsignalled stays alive so releasing the swap chain and queue cancels the held present behind the closed gate
  }
  {
    const unsigned next_id = frames + 1;
    auto mark = [&](NV_LATENCY_MARKER_TYPE type) {
      NV_LATENCY_MARKER_PARAMS marker{};
      marker.version = NV_LATENCY_MARKER_PARAMS_VER1;
      marker.frameID = next_id;
      marker.markerType = type;
      expect(api.marker(device.Get(), &marker) == NVAPI_OK, "post-cancel marker %u", unsigned(type));
    };
    const float color[] = {0.1f, 0.8f, 0.3f, 1.0f};
    mark(SIMULATION_START);
    mark(RENDERSUBMIT_START);
    if (clear(chain.Get(), color)) {
      mark(RENDERSUBMIT_END);
      mark(PRESENT_START);
      if (ok(chain->Present(0, 0), "post-cancel Present")) {
        mark(PRESENT_END);
        if (drain()) {
          NV_LATENCY_RESULT_PARAMS result{};
          result.version = NV_LATENCY_RESULT_PARAMS_VER1;
          // the cancelled queue's last release can run asynchronously on its held-work teardown path
          auto deadline = GetTickCount64() + 1000;
          bool published = false;
          do {
            if (!expect(api.latency(device.Get(), &result) == NVAPI_OK, "post-cancel GetLatency failed"))
              break;
            if (result.frameReport[63].frameID == next_id) {
              published = true;
              break;
            }
            Sleep(5);
          } while (GetTickCount64() < deadline);
          expect(
              published,
              "post-cancel frame %u blocked behind cancelled present (latest=%llu)", next_id,
              (unsigned long long)result.frameReport[63].frameID
          );
          for (const auto &r : result.frameReport)
            expect(r.frameID != 99001, "cancelled present reported as displayed");
        }
      }
    }
  }
  CloseHandle(event);
}

int
main() {
  step("load NVAPI Reflex");
  auto library = LoadLibraryA("nvapi64.dll");
  auto query = library ? GetProcAddress(library, "nvapi_QueryInterface") : nullptr;
  if (!expect(query, "missing nvapi_QueryInterface"))
    return verdict();
  Api api{query};
  auto initialize = function<decltype(&NvAPI_Initialize)>(query, "NvAPI_Initialize");
  auto unload = function<decltype(&NvAPI_Unload)>(query, "NvAPI_Unload");
  if (!expect(
          initialize && unload && api.status && api.mode && api.sleep && api.sync && api.marker && api.latency &&
              api.async && api.notify,
          "missing NVAPI function"
      ) ||
      !expect(initialize() == NVAPI_OK, "NvAPI_Initialize failed"))
    return verdict();
  foreignDevice(api);
  for (auto run : {d3d11, d3d12}) {
    HWND window = CreateWindowExW(
        0, L"STATIC", L"Reflex", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 20, 20, 680, 540, nullptr, nullptr,
        GetModuleHandleW(nullptr), nullptr
    );
    if (expect(window, "window creation failed")) {
      run(api, window);
      DestroyWindow(window);
    }
  }
  expect(unload() == NVAPI_OK, "NvAPI_Unload failed");
  FreeLibrary(library);
  return verdict();
}
