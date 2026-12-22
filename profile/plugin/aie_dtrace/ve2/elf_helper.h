// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Advanced Micro Devices, Inc. All rights reserved
#ifndef XDP_AIE_DTRACE_VE2_ELF_HELPER_H
#define XDP_AIE_DTRACE_VE2_ELF_HELPER_H

#include <string>
#include <vector>

namespace xdp {

// Serialize an ELF to a byte buffer from an opaque elf_impl pointer.
// Isolated in its own translation unit to avoid ELFIO / system <elf.h>
// header conflicts.
std::vector<char>
get_elf_buffer(void* elf_handle);

// FlexMLRT's elf_uid format: 32 lowercase hex digits, or empty if unavailable.
std::string
get_elf_cfg_uuid(void* elf_handle);

} // namespace xdp

#endif
