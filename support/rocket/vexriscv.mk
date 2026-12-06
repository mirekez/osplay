VEXRISCV_PREFIX ?= riscv32-unknown-linux-gnu-
VEXRISCV_SYSROOT ?= $(shell $(VEXRISCV_PREFIX)gcc -print-sysroot 2>/dev/null)
VEXRISCV_USER_BUILD := $(BUILD)/tests/busybox-vexriscv
VEXRISCV_FLAGS = --target=riscv32-unknown-elf -march=rv32imafd_zicsr_zifencei -mabi=ilp32d \
  $(RV_COMMON_FLAGS) $(KERNEL_CXX_HEADERS) --sysroot=$(VEXRISCV_SYSROOT) \
  -isystem $(VEXRISCV_SYSROOT)/usr/include -DOSPLAY_ROCKET -DOSPLAY_INTERACTIVE \
  -DOSPLAY_VEXRISCV -DOSPLAY_VENUS -DOSPLAY_VENUS_ARCHIVE
VEXRISCV_SOURCES = $(filter-out drivers/net/rocket.cpp,$(ROCKET_SOURCES)) drivers/net/rocket64.cpp
VEXRISCV_OBJECTS = $(addprefix $(BUILD)/vexriscv/,$(addsuffix .o,$(basename $(VEXRISCV_SOURCES)))) \
  $(addprefix $(BUILD)/vexriscv/,hash.o rootfs.o busybox.o dropbear.o)
# Keep the UARTTSI boot entry and root filesystem at the shared board addresses.
VEXRISCV_LINKER_SCRIPT := kernel/arch/riscv64/linker.ld

$(VEXRISCV_OBJECTS): Makefile support/rocket/vexriscv.mk
$(BUILD)/vexriscv/%.o: %.cpp $(KERNEL_CXX_READY)
	@mkdir -p $(@D)
	$(CXX) $(VEXRISCV_FLAGS) -c $< -o $@
$(BUILD)/vexriscv/%.o: %.S
	@mkdir -p $(@D)
	$(CXX) $(VEXRISCV_FLAGS) -x assembler-with-cpp -c $< -o $@
$(BUILD)/vexriscv/hash.o: $(KERNEL_CXX_READY)
	@mkdir -p $(@D)
	$(CXX) $(VEXRISCV_FLAGS) -c $(KERNEL_CXX_HASH) -o $@

$(BUILD)/vexriscv/rootfs.o: VEXRISCV_IMAGE := $(VEXRISCV_USER_BUILD)/rootfs.ext4
$(BUILD)/vexriscv/rootfs.o: VEXRISCV_SECTION := .rocket_disk,alloc,load,data,contents
$(BUILD)/vexriscv/busybox.o: VEXRISCV_IMAGE := $(VEXRISCV_USER_BUILD)/busybox/busybox
$(BUILD)/vexriscv/busybox.o: VEXRISCV_SECTION := .user_busybox,alloc,load,readonly,data,contents
$(BUILD)/vexriscv/dropbear.o: VEXRISCV_IMAGE := $(VEXRISCV_USER_BUILD)/dropbear-source/dropbear
$(BUILD)/vexriscv/dropbear.o: VEXRISCV_SECTION := .user_dropbear,alloc,load,readonly,data,contents
$(BUILD)/vexriscv/rootfs.o $(BUILD)/vexriscv/busybox.o $(BUILD)/vexriscv/dropbear.o: $(VEXRISCV_USER_BUILD)/rootfs.ext4
	@mkdir -p $(@D)
	$(VEXRISCV_PREFIX)objcopy -I binary -O elf32-littleriscv -B riscv \
	  --rename-section .data=$(VEXRISCV_SECTION) $(VEXRISCV_IMAGE) $@

$(BUILD)/osplay-vexriscv-rv32.elf: $(VEXRISCV_OBJECTS) $(VEXRISCV_LINKER_SCRIPT)
	$(VEXRISCV_PREFIX)ld -m elf32lriscv -nostdlib --no-relax --gc-sections -T $(VEXRISCV_LINKER_SCRIPT) \
	  -Map $(@:.elf=.map) -o $@ $(VEXRISCV_OBJECTS) $$($(VEXRISCV_PREFIX)gcc -print-libgcc-file-name)
	$(LLVM_READELF) -h -l $@ > $(@:.elf=.headers.txt)
.PHONY: vexriscv-kernel
vexriscv-kernel: $(BUILD)/osplay-vexriscv-rv32.elf
-include $(VEXRISCV_OBJECTS:.o=.d)
