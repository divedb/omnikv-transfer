# SPDX-FileCopyrightText: Copyright (c) 2026 omnikv-transfer contributors.
# SPDX-License-Identifier: Apache-2.0
#
# omnikv-transfer worker. Enabled by -Domnikv_transfer_path=<source tree>;
# the library is header-only, so only its include tree is needed. ASIO comes
# from NIXLBench's own wrap, the same minor release line the library vendors.

if omnikv_available
  omnikv_worker_sources = [
    'omnikv_worker.cpp',
    'omnikv_worker.h',
  ]

  omnikv_worker_lib = static_library('omnikvWorker',
    omnikv_worker_sources,
    include_directories: [inc_dir] + omnikv_inc,
    dependencies: [openmp_dep, nixl_lib, tomlplusplus_dep, asio_dep],
  )
endif
