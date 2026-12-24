# the driver NVAPI reports; it writes the device list, which it puts back, so it runs alone
test('nvapi_driver', executable('nvapi_driver', ['nvapi_driver.cpp'],
                                include_directories : include_directories('../../external/nvapi')),
     is_parallel : false, timeout : 300)
if test_d3d12
  test('nvapi_reflex', executable('nvapi_reflex', 'nvapi_reflex.cpp',
                                 include_directories : include_directories('../../external/nvapi'),
                                 link_args : ['-ld3d11', '-ld3d12', '-ldxgi', '-luser32', '-lgdi32']),
       env : ['MULLION_ENABLE_NVEXT=1'], is_parallel : false, timeout : 300)
  test('nvapi_reflex_pacing', executable('nvapi_reflex_pacing', 'nvapi_reflex_pacing.cpp',
                                        include_directories : include_directories('../../external/nvapi'),
                                        link_args : ['-ld3d11', '-ld3d12']),
       env : ['MULLION_ENABLE_NVEXT=1'], suite : 'timing', is_parallel : false, timeout : 300)
  # NVAPI's ray tracing functions, on a D3D12 device's structures, through DXIL's ray queries
  test('nvapi_raytracing_dxil', executable('nvapi_raytracing', ['nvapi_raytracing.cpp'], dependencies : d3d12_test_deps,
                                           include_directories : include_directories('../../external/nvapi')),
       args : ['dxil'], env : ['MULLION_ENABLE_NVEXT=1'], timeout : 600)
endif
