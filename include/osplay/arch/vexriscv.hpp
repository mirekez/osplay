#pragma once

#include <osplay/base.hpp>

namespace osplay::arch::vexriscv {

inline void synchronize_instructions() {
  asm volatile("fence rw, rw; fence.i" ::: "memory");
}

// FLD/FSD preserve all bits in one access over the 64-bit data port.
inline u64 read_mmio64(const volatile u64* address) {
  u64 value;
  asm volatile("fld ft0, 0(%1); fsd ft0, 0(%0)"
               : : "r"(&value), "r"(address) : "ft0", "memory");
  return value;
}

inline void write_mmio64(volatile u64* address, u64 value) {
  asm volatile("fld ft0, 0(%0); fsd ft0, 0(%1)"
               : : "r"(&value), "r"(address) : "ft0", "memory");
}

// The VexRiscv D-cache is write-through. Its management instruction discards
// the line selected by rs1, or every line when rs1 is x0.
inline void invalidate_data(uword address, uword bytes) {
  asm volatile("fence iorw, iorw" ::: "memory");
  constexpr uword line_bytes = 64;
  constexpr uword cache_bytes = 4096;
  if (bytes >= cache_bytes) {
    asm volatile(".insn i 0x0f, 5, zero, zero, 0" ::: "memory");
  } else {
    for (uword line = align_down(address, line_bytes); line < address + bytes;
         line += line_bytes) {
      asm volatile(".insn i 0x0f, 5, zero, %0, 0" : : "r"(line) : "memory");
    }
  }
  asm volatile("fence iorw, iorw" ::: "memory");
}

}
