// NVAPI Reflex V1, NvAPI_D3D_Sleep, NV_SET_SLEEP_MODE_PARAMS and NV_SET_REFLEX_SYNC_PARAMS in nvapi.h.
// Mullion's opt-in Sleep paces to minimumIntervalUs except while Reflex Sync owns the cadence. the timing
// tolerances here are for Wine. each override runs with the opposite dxgi.reflexPacing setting in a fresh process.
// https://github.com/NVIDIA/nvapi/blob/main/nvapi.h
// SPDX-License-Identifier: LGPL-2.1-or-later
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <string>
#define __NVAPI_EMPTY_SAL
#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunknown-attributes"
#endif
#include "nvapi.h"
#ifdef __clang__
#pragma clang diagnostic pop
#endif
#include "nvapi_interface.h"
#undef __NVAPI_EMPTY_SAL
#include "../trace.hpp"

using Microsoft::WRL::ComPtr;

template <typename F>
static F
function(FARPROC query, const char *name) {
  auto lookup = std::bit_cast<void *(__cdecl *)(NvU32)>(query);
  for (auto &entry : nvapi_interface_table)
    if (!std::strcmp(entry.func, name))
      return std::bit_cast<F>(lookup(entry.id));
  return nullptr;
}

struct Api {
  FARPROC query;
  decltype(&NvAPI_D3D_SetSleepMode) mode = function<decltype(mode)>(query, "NvAPI_D3D_SetSleepMode");
  decltype(&NvAPI_D3D_GetSleepStatus) status = function<decltype(status)>(query, "NvAPI_D3D_GetSleepStatus");
  decltype(&NvAPI_D3D_Sleep) sleep = function<decltype(sleep)>(query, "NvAPI_D3D_Sleep");
  decltype(&NvAPI_D3D_SetReflexSync) sync = function<decltype(sync)>(query, "NvAPI_D3D_SetReflexSync");
};

template <unsigned Calls>
static void
measure(const Api &api, IUnknown *device, bool paced) {
  static_assert(Calls > 1);
  LARGE_INTEGER frequency{}, start{}, previous{};
  if (!expect(QueryPerformanceFrequency(&frequency) && frequency.QuadPart > 0, "QPC frequency unavailable") ||
      !expect(QueryPerformanceCounter(&start), "QPC unavailable"))
    return;
  previous = start;
  std::array<double, Calls - 1> intervals{};
  for (unsigned i = 0; i < Calls; ++i) {
    if (!expect(api.sleep(device) == NVAPI_OK, "Sleep %u failed", i))
      return;
    LARGE_INTEGER now{};
    if (!expect(QueryPerformanceCounter(&now) && now.QuadPart >= previous.QuadPart, "invalid QPC at Sleep %u", i))
      return;
    if (i)
      intervals[i - 1] = (now.QuadPart - previous.QuadPart) * 1000.0 / frequency.QuadPart;
    previous = now;
  }
  double elapsed = (previous.QuadPart - start.QuadPart) * 1000.0 / frequency.QuadPart;
  if (paced) {
    std::sort(intervals.begin(), intervals.end());
    double median = intervals[intervals.size() / 2];
    std::printf("%u calls in %.3f ms, median %.3f ms\n", Calls, elapsed, median);
    expect(elapsed >= 200 && elapsed <= 380, "paced Sleep took %.3f ms", elapsed);
    expect(median >= 7.5 && median <= 9.5, "median interval %.3f ms", median);
  } else {
    expect(elapsed < 40, "%u unpaced calls took %.3f ms", Calls, elapsed);
  }
  NV_GET_SLEEP_STATUS_PARAMS status{};
  status.version = NV_GET_SLEEP_STATUS_PARAMS_VER1;
  if (!expect(api.status(device, &status) == NVAPI_OK, "GetSleepStatus failed"))
    return;
  expect(
      status.bUseGameSleep && status.bLowLatencyMode && (paced || status.sleepIntervalUs == 8333),
      "Sleep status, used %u mode %u interval %u", unsigned(status.bUseGameSleep), unsigned(status.bLowLatencyMode),
      unsigned(status.sleepIntervalUs)
  );
}

static void
exercise(const Api &api, IUnknown *device, unsigned version, bool enabled) {
  step("D3D%u Sleep at 8333 us, MULLION_REFLEX_PACING=%u", version, unsigned(enabled));
  NV_SET_SLEEP_MODE_PARAMS mode{};
  mode.version = NV_SET_SLEEP_MODE_PARAMS_VER1;
  mode.bLowLatencyMode = true;
  mode.bLowLatencyBoost = true;
  mode.minimumIntervalUs = 8333;
  if (!expect(api.mode(device, &mode) == NVAPI_OK, "SetSleepMode failed"))
    return;
  if (!enabled) {
    measure<20>(api, device, false);
    return;
  }
  measure<30>(api, device, true);
  step("D3D%u Frame Generation bypass", version);
  NV_SET_REFLEX_SYNC_PARAMS sync{};
  sync.version = NV_SET_REFLEX_SYNC_PARAMS_VER1;
  sync.bEnable = 1;
  sync.vblankIntervalUs = 16667;
  if (!expect(api.sync(device, &sync) == NVAPI_OK, "enabling Reflex Sync failed"))
    return;
  measure<15>(api, device, false);
  step("D3D%u resume after Reflex Sync", version);
  sync.bEnable = 0;
  sync.bDisable = 1;
  if (expect(api.sync(device, &sync) == NVAPI_OK, "disabling Reflex Sync failed"))
    measure<30>(api, device, true);
}

static void
run(bool enabled) {
  step("load NVAPI Reflex");
  auto library = LoadLibraryW(L"nvapi64.dll");
  if (!expect(library, "nvapi64.dll did not load"))
    return;
  auto query = GetProcAddress(library, "nvapi_QueryInterface");
  if (expect(query, "missing nvapi_QueryInterface")) {
    Api api{query};
    auto initialize = function<decltype(&NvAPI_Initialize)>(query, "NvAPI_Initialize");
    auto unload = function<decltype(&NvAPI_Unload)>(query, "NvAPI_Unload");
    if (expect(initialize && unload && api.mode && api.status && api.sleep && api.sync, "missing NVAPI function") &&
        expect(initialize() == NVAPI_OK, "NvAPI_Initialize failed")) {
      ComPtr<ID3D12Device> d12;
      HRESULT hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d12));
      if (expect(SUCCEEDED(hr), "D3D12CreateDevice returned %#lx", (unsigned long)hr))
        exercise(api, d12.Get(), 12, enabled);
      d12.Reset();
      ComPtr<ID3D11Device> d11;
      hr = D3D11CreateDevice(
          nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &d11, nullptr, nullptr
      );
      if (expect(SUCCEEDED(hr), "D3D11CreateDevice returned %#lx", (unsigned long)hr))
        exercise(api, d11.Get(), 11, enabled);
      d11.Reset();
      expect(unload() == NVAPI_OK, "NvAPI_Unload failed");
    }
  }
  FreeLibrary(library);
}

static void
child(bool enabled) {
  step("MULLION_REFLEX_PACING=%u overrides dxgi.reflexPacing=%s", unsigned(enabled), enabled ? "False" : "True");
  wchar_t exe[MAX_PATH];
  DWORD length = GetModuleFileNameW(nullptr, exe, MAX_PATH);
  if (!expect(length && length < MAX_PATH, "cannot locate executable") ||
      !expect(
          SetEnvironmentVariableW(L"MULLION_CONFIG", enabled ? L"dxgi.reflexPacing=False" : L"dxgi.reflexPacing=True"),
          "setting MULLION_CONFIG failed"
      ) ||
      !expect(SetEnvironmentVariableW(L"MULLION_REFLEX_PACING", enabled ? L"1" : L"0"), "setting override failed"))
    return;
  std::wstring command = std::wstring(L"\"") + exe + (enabled ? L"\" on" : L"\" off");
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESTDHANDLES;
  startup.hStdOutput = startup.hStdError = GetStdHandle(STD_OUTPUT_HANDLE);
  SetHandleInformation(startup.hStdOutput, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
  PROCESS_INFORMATION process{};
  if (!expect(
          CreateProcessW(exe, command.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &startup, &process),
          "could not start child"
      ))
    return;
  CloseHandle(process.hThread);
  if (expect(WaitForSingleObject(process.hProcess, 120000) == WAIT_OBJECT_0, "child did not finish")) {
    DWORD status = 1;
    if (expect(GetExitCodeProcess(process.hProcess, &status), "missing child exit code"))
      expect(!status, "child failed, status %lu", status);
  } else {
    TerminateProcess(process.hProcess, 1);
    WaitForSingleObject(process.hProcess, 5000);
  }
  CloseHandle(process.hProcess);
}

int
main(int argc, char **argv) {
  if (argc == 2) {
    run(!std::strcmp(argv[1], "on"));
    return trace::wrong != 0;
  }
  child(false);
  child(true);
  return verdict();
}
