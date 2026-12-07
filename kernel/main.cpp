#include <osplay/arch.hpp>
#include <drivers/fs/root.hpp>
#include <drivers/uart/uart.hpp>
#include <osplay/kernel.hpp>
#ifdef OSPLAY_VEXRISCV
#include <osplay/arch/vexriscv.hpp>
#endif
#ifdef OSPLAY_VENUS
#include <osplay/abi/venus.hpp>
#endif
#ifdef OSPLAY_RV64
#include <drivers/storage/rocket_ramdisk.hpp>
#endif

extern "C" void* memcpy(void*, const void*, osplay::usize);
extern "C" void* memset(void*, int, osplay::usize);
extern "C" void trap_entry();
#ifdef OSPLAY_INTERACTIVE
extern "C" unsigned char __embedded_busybox_begin[];
extern "C" unsigned char __embedded_busybox_end[];
extern "C" unsigned char __embedded_dropbear_begin[];
extern "C" unsigned char __embedded_dropbear_end[];
#endif

namespace osplay {
namespace {

#ifdef OSPLAY_TRIBE
inline constexpr u32 plic_m_enable = 0x82012000;
inline constexpr u32 plic_s_enable = 0x82012080;
#else
inline constexpr u32 plic_m_enable = 0x0c002000;
inline constexpr u32 plic_s_enable = 0x0c002080;
#endif
#if !defined(OSPLAY_TRIBE) && !defined(OSPLAY_ROCKET)
inline constexpr u32 sifive_test = 0x00100000;
#endif

struct [[gnu::packed]] ElfHeader {
  u8 ident[16];
  u16 type;
  u16 machine;
  u32 version;
  uword entry;
  uword program_offset;
  uword section_offset;
  u32 flags;
  u16 header_size;
  u16 program_entry_size;
  u16 program_count;
  u16 section_entry_size;
  u16 section_count;
  u16 section_names;
};

struct [[gnu::packed]] ProgramHeader {
  u32 type;
#ifdef OSPLAY_RV64
  u32 flags;
#endif
  uword offset;
  uword virtual_address;
  uword physical_address;
  uword file_size;
  uword memory_size;
#ifndef OSPLAY_RV64
  u32 flags;
#endif
  uword alignment;
};

struct Image {
  u32 entry;
  u32 program_headers;
  u32 program_count;
  u32 brk;
  u32 mutable_begin;
};

struct Aux {
  uword type;
  uword value;
};

[[nodiscard]] bool valid_elf(const ElfHeader& header, u32 file_size) {
  return header.ident[0] == 0x7f && header.ident[1] == 'E' &&
         header.ident[2] == 'L' && header.ident[3] == 'F' &&
         header.ident[4] == (sizeof(uword) == 8 ? 2 : 1) && header.ident[5] == 1 && header.type == 2 &&
         header.machine == 243 &&
         user_memory.contains(header.entry, 1) &&
         header.program_entry_size == sizeof(ProgramHeader) &&
         header.program_offset <= file_size &&
         header.program_count <=
             (file_size - header.program_offset) / sizeof(ProgramHeader);
}

[[nodiscard]] bool read_file(const drivers::fs::root::Node& file, u32 offset,
                             void* output, u32 size) {
  const auto result = drivers::fs::root::read(
      file, offset, reinterpret_cast<u8*>(output), size);
  return result && (*result) == size;
}

template <typename Reader>
[[nodiscard]] bool load_image_from(u32 file_size, Reader read, Image& image,
                                   bool writable_only,
                                   u32 preloaded_base) {
  ElfHeader header{};
  if (file_size < sizeof(header) ||
      !read(0, &header, sizeof(header)) ||
      !valid_elf(header, file_size)) {
    return false;
  }

  u32 image_end = user_begin;
  u32 mutable_begin = user_end;
  u32 program_headers = 0;
  // Validate every loadable segment before overwriting the current image.
  for (u32 i = 0; i < header.program_count; ++i) {
    ProgramHeader segment{};
    const u32 program_offset =
        header.program_offset + i * sizeof(ProgramHeader);
    if (!read(program_offset, &segment, sizeof(segment))) {
      return false;
    }
    constexpr u32 interpreter = 3;
    if (segment.type == interpreter) {
      return false;
    }
    if (segment.type != 1) {
      continue;
    }
    if (segment.file_size > segment.memory_size ||
        segment.offset > file_size ||
        segment.file_size > file_size - segment.offset ||
        !user_memory.contains(segment.virtual_address, segment.memory_size)) {
      return false;
    }
    const u32 program_table_size =
        header.program_count * sizeof(ProgramHeader);
    if (header.program_offset >= segment.offset &&
        program_table_size <= segment.file_size &&
        header.program_offset - segment.offset <=
            segment.file_size - program_table_size) {
      program_headers =
          segment.virtual_address + header.program_offset - segment.offset;
    }
    constexpr u32 writable = 2;
    const u32 end = segment.virtual_address + segment.memory_size;
    if (end > image_end) {
      image_end = end;
    }
    if ((segment.flags & writable) != 0 &&
        segment.virtual_address < mutable_begin) {
      mutable_begin = segment.virtual_address;
    }
  }

  if (program_headers == 0) {
    return false;
  }

  for (u32 i = 0; i < header.program_count; ++i) {
    ProgramHeader segment{};
    const u32 program_offset =
        header.program_offset + i * sizeof(ProgramHeader);
    if (!read(program_offset, &segment, sizeof(segment))) {
      return false;
    }
    constexpr u32 load = 1;
    constexpr u32 writable = 2;
    if (segment.type != load ||
        (writable_only && (segment.flags & writable) == 0)) {
      continue;
    }
    auto* destination = reinterpret_cast<u8*>(segment.virtual_address);
    if (preloaded_base != 0) {
      // The interactive kernel ELF contains selected executable file bytes
      // near their linked virtual addresses. Identity-mapped PT_LOAD segments
      // need no simulated SD or CPU copy.
      const u32 source_address = preloaded_base + segment.offset;
      if (segment.virtual_address != source_address) {
        const auto* source = reinterpret_cast<const u8*>(source_address);
        // A linker may place a writable PT_LOAD one page beyond its file
        // offset. Copy only that small non-identity segment, backwards when
        // the preloaded source and destination overlap.
        if (segment.virtual_address > source_address &&
            segment.virtual_address < source_address + segment.file_size) {
          for (u32 byte = segment.file_size; byte != 0; --byte) {
            destination[byte - 1] = source[byte - 1];
          }
        } else {
          memcpy(destination, source, segment.file_size);
        }
      }
    } else {
      if (!read(segment.offset, destination, segment.file_size)) {
        return false;
      }
    }
    memset(destination + segment.file_size, 0,
           segment.memory_size - segment.file_size);
  }
  image = Image{static_cast<u32>(header.entry),
                program_headers,
                header.program_count,
                align_up(image_end, static_cast<u32>(4096)),
                mutable_begin};
  return true;
}

[[nodiscard]] bool load_image(const drivers::fs::root::Node& file,
                              Image& image, bool writable_only = false) {
  if (file.type != drivers::fs::root::Type::regular ||
      file.size > 0xffffffffu) {
    return false;
  }
  const auto reader = [&file](u32 offset, void* output, u32 size) {
    return read_file(file, offset, output, size);
  };
  return load_image_from(static_cast<u32>(file.size), reader, image,
                         writable_only, 0);
}

#ifdef OSPLAY_INTERACTIVE
[[nodiscard]] bool load_preloaded_image(const drivers::fs::root::Node& file,
                                        Image& image, usize begin,
                                        usize end) {
  if (file.type != drivers::fs::root::Type::regular || begin > 0xffffffffu ||
      end < begin || file.size != end - begin || file.size > 0xffffffffu) {
    return false;
  }
  const auto reader = [begin](u32 offset, void* output, u32 size) {
    memcpy(output, reinterpret_cast<const void*>(begin + offset), size);
    return true;
  };
  return load_image_from(static_cast<u32>(file.size), reader, image, false,
                         static_cast<u32>(begin));
}

[[nodiscard]] bool load_preloaded_busybox(
    const drivers::fs::root::Node& file, Image& image) {
  return load_preloaded_image(
      file, image, reinterpret_cast<usize>(__embedded_busybox_begin),
      reinterpret_cast<usize>(__embedded_busybox_end));
}

[[nodiscard]] bool load_preloaded_dropbear(
    const drivers::fs::root::Node& file, Image& image) {
  return load_preloaded_image(
      file, image, reinterpret_cast<usize>(__embedded_dropbear_begin),
      reinterpret_cast<usize>(__embedded_dropbear_end));
}
#endif

void copy_path(char* output, const char* input) {
  u32 index = 0;
  while (index != 255 && input[index] != '\0') {
    output[index] = input[index];
    ++index;
  }
  output[index] = '\0';
}

[[nodiscard]] Image required_image(const char* path,
                                   bool writable_only = false,
                                   bool preloaded_busybox = false) {
  const auto node = drivers::fs::root::lookup(path);
  Image image{};
  if (!node) {
    write_text("OSPLAY:ELF_LOOKUP_FAILED path=");
    write_text(path);
    write_text(" error=");
    write_u32(static_cast<u32>(node.error()));
    write_text("\n");
  }
  if (!node ||
#ifdef OSPLAY_INTERACTIVE
      (preloaded_busybox ? !load_preloaded_busybox((*node), image)
                         : !load_image((*node), image, writable_only))) {
#else
      preloaded_busybox || !load_image((*node), image, writable_only)) {
#endif
    write_text("OSPLAY:BAD_ELF\n");
    shutdown(1);
  }
  return image;
}

[[nodiscard]] u32 copy_string_down(u32 cursor, const char* text) {
  u32 size = 1;
  while (text[size - 1] != '\0') {
    ++size;
  }
  cursor -= size;
  memcpy(reinterpret_cast<void*>(cursor), text, size);
  return cursor;
}

[[nodiscard]] u32 make_initial_stack(const Image& image,
                                     const char* const* arguments,
                                     u32 argument_count,
                                     const char* const* environment = nullptr,
                                     u32 environment_count = 0) {
  u32 cursor = user_stack_top;
  u32 argument_addresses[16]{};
  u32 environment_addresses[16]{};
  if (argument_count == 0 || argument_count > 16 ||
      environment_count > 16 ||
      (environment_count != 0 && environment == nullptr)) {
    write_text("OSPLAY:BAD_ARGUMENTS\n");
    shutdown(6);
  }
  for (u32 i = environment_count; i != 0; --i) {
    cursor = copy_string_down(cursor, environment[i - 1]);
    environment_addresses[i - 1] = cursor;
  }
  for (u32 i = argument_count; i != 0; --i) {
    cursor = copy_string_down(cursor, arguments[i - 1]);
    argument_addresses[i - 1] = cursor;
  }

  cursor -= 16;
  const u32 random = cursor;
  for (u32 i = 0; i < 16; ++i) {
    reinterpret_cast<u8*>(random)[i] =
        static_cast<u8>(0xa5u ^ static_cast<u8>(i * 29u));
  }

  constexpr u32 null = 0;
  const Aux aux[] = {
      {3, image.program_headers}, {4, sizeof(ProgramHeader)},
      {5, image.program_count},   {6, 4096},
      {7, 0},                     {8, 0},
      {9, image.entry},           {11, 0},
      {12, 0},                    {13, 0},
      {14, 0},                    {16, 0},
      {17, 100},                  {23, 0},
      {25, random},               {31, argument_addresses[0]},
      {0, 0},
  };
  const u32 words =
      1 + argument_count + 1 + environment_count + 1 +
      sizeof(aux) / sizeof(aux[0]) * 2;
  const u32 stack = align_down(
      cursor - words * static_cast<u32>(sizeof(uword)), static_cast<u32>(16));
  auto* out = reinterpret_cast<uword*>(stack);
  *out++ = argument_count;
  for (u32 i = 0; i < argument_count; ++i) {
    *out++ = argument_addresses[i];
  }
  *out++ = null;
  for (u32 i = 0; i < environment_count; ++i) {
    *out++ = environment_addresses[i];
  }
  *out++ = null;
  for (const auto item : aux) {
    *out++ = item.type;
    *out++ = item.value;
  }
  return stack;
}

void disable_interrupt_controllers() {
  auto* machine = reinterpret_cast<volatile u32*>(plic_m_enable);
  auto* supervisor = reinterpret_cast<volatile u32*>(plic_s_enable);
  for (u32 i = 0; i < 3; ++i) {
    machine[i] = 0;
    supervisor[i] = 0;
  }
}

[[nodiscard]] bool flat_and_device_irq_off() {
  u32 mie;
  u32 mstatus;
  u32 satp;
  asm volatile("csrr %0, mie" : "=r"(mie));
  asm volatile("csrr %0, mstatus" : "=r"(mstatus));
  asm volatile("csrr %0, satp" : "=r"(satp));
  const auto* machine = reinterpret_cast<volatile u32*>(plic_m_enable);
  const auto* supervisor = reinterpret_cast<volatile u32*>(plic_s_enable);
  bool plic_off = true;
  for (u32 i = 0; i < 3; ++i) {
    plic_off = plic_off && machine[i] == 0 && supervisor[i] == 0;
  }
  return mie == 0 && (mstatus & 8u) == 0 && satp == 0 && plic_off;
}

#ifndef OSPLAY_TRIBE
[[nodiscard]] bool protect_kernel() {
#ifdef OSPLAY_VEXRISCV
  using namespace abi::venus;
  constexpr u32 mailbox = (mailbox_begin >> 2) | (mailbox_size/8 - 1);
  constexpr u32 mmio = (mmio_begin >> 2) | (mmio_size/8 - 1);
  constexpr u32 dma = (dma_begin >> 2) | ((dma_end - dma_begin)/8 - 1);
  asm volatile("csrw pmpaddr0, %0" : : "r"(mailbox));
  asm volatile("csrw pmpaddr1, %0" : : "r"(mmio));
  asm volatile("csrw pmpaddr2, %0" : : "r"(dma));
  asm volatile("csrw pmpaddr3, %0" : : "r"(user_begin >> 2));
  asm volatile("csrw pmpaddr4, %0" : : "r"(user_end >> 2));
  asm volatile("csrw pmpaddr5, %0" : : "r"(heap_begin >> 2));
  asm volatile("csrw pmpaddr6, %0" : : "r"(heap_end >> 2));
  asm volatile("csrw pmpaddr7, %0" : : "r"(archive_end >> 2));
  constexpr u32 config0 = 0x001b1b1b;
  constexpr u32 config1 = 0x0b0b000f;
  u32 actual0, actual1;
  asm volatile("csrw pmpcfg0, %2; csrw pmpcfg1, %3; csrr %0, pmpcfg0; csrr %1, pmpcfg1"
               : "=&r"(actual0), "=r"(actual1) : "r"(config0), "r"(config1));
  return actual0 == config0 && actual1 == config1;
#elif defined(OSPLAY_VENUS)
  // Explicit device/DMA apertures precede the user TOR regions. A denying TOR
  // entry at index zero would shadow every later MMIO permission.
  constexpr u64 mmio = (abi::venus::mmio_begin >> 2) | (abi::venus::mmio_size/8 - 1);
  constexpr u64 dma = (abi::venus::dma_begin >> 2) |
                      ((abi::venus::dma_end - abi::venus::dma_begin)/8 - 1);
  asm volatile("csrw pmpaddr0, %0" : : "r"(mmio));
  asm volatile("csrw pmpaddr1, %0" : : "r"(dma));
  asm volatile("csrw pmpaddr2, %0" : : "r"(u64(user_begin) >> 2));
  asm volatile("csrw pmpaddr3, %0" : : "r"(u64(user_end) >> 2));
  // Deny the kernel/rootfs gap, then allow the archive and model heap.
  asm volatile("csrw pmpaddr4, %0" : : "r"(u64(abi::venus::user_arena_begin) >> 2));
  asm volatile("csrw pmpaddr5, %0" : : "r"(u64(abi::venus::heap_end) >> 2));
  constexpr u64 config = 0x00000b080f001b1bULL;
  asm volatile("csrw pmpcfg0, %0" : : "r"(config));
  u64 actual;
  asm volatile("csrr %0, pmpcfg0" : "=r"(actual));
  return actual == config;
#else
  const u32 lower_top = user_begin >> 2;
  const u32 user_top = user_end >> 2;
  asm volatile("csrw pmpaddr0, %0" : : "r"(lower_top));
  asm volatile("csrw pmpaddr1, %0" : : "r"(user_top));
  constexpr u32 tor_no_access = 0x08;
  constexpr u32 tor_rwx = 0x0f;
  constexpr u32 config = tor_no_access | (tor_rwx << 8);
  asm volatile("csrw pmpcfg0, %0" : : "r"(config));
  u32 actual;
  asm volatile("csrr %0, pmpcfg0" : "=r"(actual));
  return (actual & 0xffffu) == config;
#endif
}
#endif

}  // namespace

Process process{};
Scheduler scheduler{};

bool replace_with_executable(TrapFrame& frame, const char* path,
                             const char* const* arguments,
                             u32 argument_count,
                             const char* const* environment,
                             u32 environment_count) {
  if (path == nullptr || argument_count == 0 || argument_count > 16 ||
      environment_count > 16 ||
      (environment_count != 0 && environment == nullptr)) {
    return false;
  }
  const auto node = drivers::fs::root::lookup(path);
  if (!node || node->type != drivers::fs::root::Type::regular ||
      (node->mode & 0111) == 0) {
    return false;
  }
  const auto busybox_node = drivers::fs::root::lookup("/bin/busybox");
  const bool busybox = busybox_node &&
                       busybox_node->inode == node->inode;
  Image image{};
#ifdef OSPLAY_INTERACTIVE
  const auto dropbear_node =
      drivers::fs::root::lookup("/usr/sbin/dropbear");
  const bool dropbear = dropbear_node &&
                        dropbear_node->inode == node->inode;
  if (dropbear) {
    write_text("OSPLAY:DROPBEAR_PRELOAD_START\n");
  }
  const bool loaded = dropbear ? load_preloaded_dropbear((*node), image)
                               : load_image((*node), image, busybox);
  if (dropbear) {
    write_text(loaded ? "OSPLAY:DROPBEAR_PRELOAD_OK\n"
                      : "OSPLAY:DROPBEAR_PRELOAD_FAIL\n");
  }
  if (!loaded) {
#else
  if (!load_image((*node), image, busybox)) {
#endif
    return false;
  }
  process.brk = image.brk;
  process.mutable_begin = image.mutable_begin;
#ifdef OSPLAY_VENUS
  if (process.brk > user_stack_top - 1024*1024)
    return false;
  process.mmap_begin = abi::venus::heap_begin;
#else
  if (busybox) {
    process.mmap_begin = user_begin + 0x800000;
  } else {
    constexpr u32 heap_reserve = 512 * 1024;
    if (process.brk > user_stack_top - heap_reserve) {
      return false;
    }
    process.mmap_begin = align_up(process.brk + heap_reserve,
                                  static_cast<u32>(4096));
  }
#endif
  process.mmap_cursor = process.mmap_begin;
#if defined(OSPLAY_RV64) || defined(OSPLAY_VEXRISCV)
  process.mappings = {};
#endif
  const u32 stack = make_initial_stack(image, arguments, argument_count,
                                       environment, environment_count);
  for (auto& value : frame.x) {
    value = 0;
  }
  frame.x[2] = stack;
  frame.mepc = image.entry;
  process.image = busybox ? 0 : 1;
  copy_path(process.executable_path, path);
  process.image_replaced = true;
  return true;
}

void restore_busybox_image() {
  static_cast<void>(required_image("/bin/busybox"));
}

bool restore_executable_image(const char* path) {
  const auto node = drivers::fs::root::lookup(path);
  Image image{};
#ifdef OSPLAY_INTERACTIVE
  const auto dropbear_node =
      drivers::fs::root::lookup("/usr/sbin/dropbear");
  if (node && dropbear_node && node->inode == dropbear_node->inode) {
    return load_preloaded_dropbear((*node), image);
  }
#endif
  return node && load_image((*node), image);
}

void start_stress_ng(TrapFrame& frame) {
  constexpr const char* arguments[] = {
      "stress-ng", "--cpu",        "1", "--cpu-method", "loop",
      "--cpu-ops", "4",            "--verify",
      "--metrics-brief",
  };
  if (!replace_with_executable(
          frame, "/bin/stress-ng", arguments,
          sizeof(arguments) / sizeof(arguments[0]))) {
    write_text("OSPLAY:STRESS_NG_ARGUMENTS_BAD\n");
    shutdown(6);
  }
}

void uart_put(char value) {
#ifdef OSPLAY_INTERACTIVE
  // The interactive UART is attached directly to a host terminal. A line feed
  // alone preserves the cursor column there, so implement the advertised
  // ONLCR behavior and start each new line at column zero.
  if (value == '\n') {
    drivers::uart::put('\r');
  }
#endif
  drivers::uart::put(static_cast<u8>(value));
}

void uart_write(const char* data, u32 size) {
  for (u32 i = 0; i < size; ++i) {
    uart_put(data[i]);
  }
}

void write_text(const char* text) {
  while (*text != '\0') {
    uart_put(*text++);
  }
}

void write_u32(u32 value) {
  char digits[10];
  u32 count = 0;
  do {
    digits[count++] = static_cast<char>('0' + value % 10);
    value /= 10;
  } while (value != 0);
  while (count != 0) {
    uart_put(digits[--count]);
  }
}

[[noreturn]] void shutdown(u32 code) {
  process.exit_code = code;
#ifdef OSPLAY_ROCKET
  extern void rocket_shutdown(u32);
  rocket_shutdown(code);
#elif !defined(OSPLAY_TRIBE)
  *reinterpret_cast<volatile u32*>(sifive_test) =
      code == 0 ? 0x5555 : ((code << 16) | 0x3333);
#endif
  for (;;) {
    asm volatile("wfi");
  }
}

}  // namespace osplay

namespace osplay {
void initialize_kernel_tables();
bool kernel_cxx_smoke();
}

extern "C" void kernel_main() {
  using namespace osplay;
  asm volatile("csrw mie, zero");
  asm volatile("csrw satp, zero");
  asm volatile("csrw mtvec, %0" : : "r"(trap_entry));
  disable_interrupt_controllers();

  static_cast<void>(drivers::uart::initialize());
  write_text("OSPLAY:BOOT\n");
  initialize_kernel_tables();
  if (!kernel_cxx_smoke()) {
    write_text("OSPLAY:KERNEL_CXX_FAIL\n");
    shutdown(32);
  }
  write_text("OSPLAY:KERNEL_CXX_OK\n");
  if (!flat_and_device_irq_off()) {
    write_text("OSPLAY:PLATFORM_STATE_BAD\n");
    shutdown(3);
  }
  write_text("OSPLAY:FLAT_DEVICE_IRQ_OFF\n");
  const bool network_ready = network::initialize();
#ifndef OSPLAY_INTERACTIVE
  if (network_ready) {
    static_cast<void>(network::boot_probe());
  }
#else
  if (network_ready) {
    network::Ifreq32 request{};
    network::write_interface_name(request.name);
    network::write_sockaddr_ipv4(
        request.value.address, Ipv4Address{{192, 168, 76, 2}});
    static_cast<void>(network::interface_ioctl(network::siocsifaddr, request));
    network::write_sockaddr_ipv4(
        request.value.address, Ipv4Address{{255, 255, 255, 0}});
    static_cast<void>(
        network::interface_ioctl(network::siocsifnetmask, request));
  }
#if defined(OSPLAY_VEXRISCV)
  write_text("OSPLAY:VEXRISCV_INTERACTIVE\n");
#elif defined(OSPLAY_ROCKET)
  write_text("OSPLAY:ROCKET_INTERACTIVE\n");
#else
  write_text("OSPLAY:TRIBE_INTERACTIVE\n");
#endif
#endif
  if (!drivers::fs::root::initialize()) {
    write_text("OSPLAY:EXT4_ROOT_FAIL\n");
    shutdown(8);
  }
  write_text("OSPLAY:EXT4_ROOT_OK\n");
#ifdef OSPLAY_RV64
  if (!drivers::storage::initialize_rocket_ramdisk()) {
    write_text("OSPLAY:WEIGHTS_DISK_FAIL\n");
    shutdown(9);
  }
#endif
  const auto image = required_image(
      "/bin/busybox", false,
#ifdef OSPLAY_INTERACTIVE
      true
#else
      false
#endif
  );
  process.brk = image.brk;
  process.mutable_begin = image.mutable_begin;
#ifdef OSPLAY_VENUS
  process.mmap_begin = abi::venus::heap_begin;
#else
  process.mmap_begin = user_begin + 0x800000;
#endif
  process.mmap_cursor = process.mmap_begin;
#if defined(OSPLAY_RV64) || defined(OSPLAY_VEXRISCV)
  process.mappings = {};
#endif
  process.pid = 1;
  process.parent_pid = 0;
  process.process_group = 1;
  process.session = 1;
  copy_path(process.current_directory, "/");
  copy_path(process.executable_path, "/bin/busybox");
#if defined(OSPLAY_ROCKET_RAMDISK_TEST) || defined(OSPLAY_ROCKET_APPLICATION_TEST)
  // Exercise the real interactive shell and syscalls without unrelated SSH
  // startup or the listener's expensive flat-address-space image swaps.
  constexpr const char* arguments[] = {"busybox", "sh", "-i", "+m"};
#elif defined(OSPLAY_INTERACTIVE)
  // The PID 1 login shell sources /etc/profile to start Dropbear at boot.
  constexpr const char* arguments[] = {
      "busybox", "sh", "-il", "+m"};
#else
  constexpr const char* arguments[] = {
      "busybox", "sh", "-c",
      "echo OSPLAY_WRITE_OK >/write-test; "
      "cat /write-test; "
      "mv /write-test /write-moved; "
      "cat /write-moved; "
      "rm /write-moved; "
      "test ! -e /write-moved; "
      "sync; echo OSPLAY_BUSYBOX_OK"};
#endif
  const u32 stack = make_initial_stack(
      image, arguments, sizeof(arguments) / sizeof(arguments[0]));
  const u32 probe = process.brk;
  const u32 probe_size =
      static_cast<u32>(uncooperative_probe_end - uncooperative_probe_begin);
  if (!user_memory.contains(probe, probe_size)) {
    write_text("OSPLAY:PROBE_REGION_BAD\n");
    shutdown(5);
  }
  memcpy(reinterpret_cast<void*>(probe), uncooperative_probe_begin, probe_size);
  process.brk = align_up(probe + probe_size, static_cast<u32>(4096));

#ifdef OSPLAY_TRIBE
  // Minimal Tribe excludes the optional PMP CSR range.
  write_text("OSPLAY:PMP_UNAVAILABLE\n");
  write_text("OSPLAY:TRIBE_POLLING\n");
#ifdef OSPLAY_INTERACTIVE
  arch::start_scheduler_timer();
  write_text("OSPLAY:NETWORK_TIMER_ON\n");
#endif
  enter_user(image.entry, stack);
#else
  if (!protect_kernel()) {
    write_text("OSPLAY:PMP_BAD\n");
    shutdown(4);
  }
  write_text("OSPLAY:PMP_ON\n");
#ifdef OSPLAY_INTERACTIVE
  arch::start_scheduler_timer();
  write_text("OSPLAY:NETWORK_TIMER_ON\n");
  enter_user(image.entry, stack);
#else
  scheduler.start_next_on_timer(image.entry, stack);
  arch::start_scheduler_timer();
  write_text("OSPLAY:SCHED_TIMER_ON\n");
  write_text("OSPLAY:UNCOOPERATIVE_ENTRY\n");
  enter_user(probe, stack - 4096);
#endif
#endif
}

extern "C" void trap_handler(osplay::TrapFrame* frame) {
  using namespace osplay;
  constexpr u32 user_ecall = 8;
#if defined(OSPLAY_INTERACTIVE) && defined(OSPLAY_VENUS)
  // Venus can issue thousands of cache-maintenance calls for a single replay.
  // The network remains serviced by the scheduler timer and other traps.
  const bool cache_maintenance = frame->mcause == user_ecall &&
      (frame->x[17] == abi::venus::cache_range ||
       frame->x[17] == abi::venus::cache_rows);
  if (!cache_maintenance) {
    network::poll();
  }
#elif defined(OSPLAY_INTERACTIVE)
  network::poll();
#endif
#ifdef OSPLAY_TRIBE
  constexpr u32 illegal_instruction = 2;
  if (frame->mcause == illegal_instruction) {
    const u32 instruction = frame->mtval;
    const u32 opcode = instruction & 0x7fu;
    const u32 function3 = (instruction >> 12) & 7u;
    if (opcode == 0x2fu && function3 == 2u) {
      const u32 destination = (instruction >> 7) & 31u;
      const u32 source1 = (instruction >> 15) & 31u;
      const u32 source2 = (instruction >> 20) & 31u;
      const u32 operation = instruction >> 27;
      const u32 address = frame->x[source1];
      static u32 reservation{};
      static bool reservation_valid{};
      if (user_memory.contains(address, sizeof(u32)) &&
          user_memory.aligned(address, alignof(u32))) {
        auto* memory = reinterpret_cast<volatile u32*>(address);
        const u32 old = *memory;
        u32 result = old;
        bool handled = true;
        bool write = true;
        switch (operation) {
          case 0x02:  // LR.W
            reservation = address;
            reservation_valid = true;
            write = false;
            break;
          case 0x03:  // SC.W
            result = reservation_valid && reservation == address ? 0u : 1u;
            if (result == 0) {
              *memory = frame->x[source2];
            }
            reservation_valid = false;
            write = false;
            break;
          case 0x00:  // AMOADD.W
            result = old + frame->x[source2];
            break;
          case 0x01:  // AMOSWAP.W
            result = frame->x[source2];
            break;
          case 0x04:  // AMOXOR.W
            result = old ^ frame->x[source2];
            break;
          case 0x08:  // AMOOR.W
            result = old | frame->x[source2];
            break;
          case 0x0c:  // AMOAND.W
            result = old & frame->x[source2];
            break;
          case 0x10:  // AMOMIN.W
            result = static_cast<i32>(old) <
                             static_cast<i32>(frame->x[source2])
                         ? old
                         : frame->x[source2];
            break;
          case 0x14:  // AMOMAX.W
            result = static_cast<i32>(old) >
                             static_cast<i32>(frame->x[source2])
                         ? old
                         : frame->x[source2];
            break;
          case 0x18:  // AMOMINU.W
            result = old < frame->x[source2] ? old : frame->x[source2];
            break;
          case 0x1c:  // AMOMAXU.W
            result = old > frame->x[source2] ? old : frame->x[source2];
            break;
          default:
            handled = false;
            break;
        }
        if (handled) {
          if (write) {
            *memory = result;
            reservation_valid = false;
            result = old;
          }
          if (destination != 0) {
            frame->x[destination] = result;
          }
          frame->mepc += 4;
          return;
        }
      }
    }
  }
#endif
  if (frame->mcause == arch::scheduler_timer_cause
#ifdef OSPLAY_INTERACTIVE
      || frame->mcause == arch::tribe_user_timer_cause
#endif
  ) {
    arch::rearm_scheduler_timer();
#ifdef OSPLAY_INTERACTIVE
    static bool reported_network_timer_tick = false;
    if (!reported_network_timer_tick) {
      reported_network_timer_tick = true;
      write_text("OSPLAY:NETWORK_TIMER_TICK\n");
    }
    return;
#else
    u32 mstatus;
    asm volatile("csrr %0, mstatus" : "=r"(mstatus));
    scheduler.on_timer(*frame, (mstatus & 8u) == 0);
    return;
#endif
  }
  if (frame->mcause == user_ecall) {
    frame->x[10] = static_cast<uword>(dispatch_syscall(*frame));
    if (process.image_replaced) {
#ifdef OSPLAY_VEXRISCV
      arch::vexriscv::synchronize_instructions();
#endif
      process.image_replaced = false;
    } else {
      frame->mepc += 4;
    }
    deliver_pending_signal(*frame);
    return;
  }
  write_text("OSPLAY:TRAP cause=");
  write_u32(frame->mcause);
  const auto write_address = [](uword value) {
    write_text("0x");
    for (u32 digit = sizeof(uword) * 2; digit != 0; --digit) {
      const char text[] = {"0123456789abcdef"[(value >> ((digit - 1) * 4)) & 15], '\0'};
      write_text(text);
    }
  };
  write_text(" pc=");
  write_address(frame->mepc);
  write_text(" value=");
  write_address(frame->mtval);
  for (const auto reg : {4u, 8u, 18u, 14u, 15u}) {
    write_text(" x");
    write_u32(reg);
    write_text("=");
    write_address(frame->x[reg]);
  }
  write_text("\n");
  shutdown(127);
}
