// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Advanced Micro Devices, Inc. All rights reserved
#define XDP_PLUGIN_SOURCE

#include "core/common/api/elf_int.h"

#include "xdp/profile/plugin/aie_dtrace/ve2/elf_helper.h"

#include <algorithm>
#include <exception>
#include <sstream>

namespace xdp {

std::vector<char>
get_elf_buffer(void* elf_handle)
{
  auto* impl = static_cast<xrt::elf_impl*>(elf_handle);
  std::stringstream ss;
  ss << std::noskipws;
  impl->save(ss);

  auto str = ss.str();
  return {str.begin(), str.end()};
}

std::string
get_elf_cfg_uuid(void* elf_handle)
{
  if (!elf_handle)
    return {};

  try {
    const auto* impl = static_cast<const xrt::elf_impl*>(elf_handle);
    const auto uuid = impl->get_aiebu_elf().get_cfg_uuid();
    if (std::all_of(uuid.begin(), uuid.end(), [](auto byte) { return byte == 0; }))
      return {};

    constexpr char hex[] = "0123456789abcdef";
    std::string result;
    result.reserve(2 * uuid.size());
    for (auto byte : uuid) {
      result += hex[byte >> 4];
      result += hex[byte & 0xf];
    }
    return result;
  }
  catch (const std::exception&) {
    // A missing or malformed .note.xrt.UID must not prevent CT generation.
    return {};
  }
}

} // namespace xdp
