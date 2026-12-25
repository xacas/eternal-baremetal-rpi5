#
# Makefile - Eternal (ESI Subleq+ VM) Bare-Metal Port for Raspberry Pi 5
#

CIRCLEHOME ?= ../circle
BUILDDIR   ?= build
TARGET      = $(BUILDDIR)/kernel_2712

# Manage header dependencies inside $(BUILDDIR) instead of the repository root
CHECK_DEPS  = 0
OPTIMIZE    = -O3

OBJS = $(BUILDDIR)/src/main.o \
       $(BUILDDIR)/src/kernel.o \
       $(BUILDDIR)/src/vm.o \
       $(BUILDDIR)/src/usbfactory.o \
       $(BUILDDIR)/xz/xz_crc32.o \
       $(BUILDDIR)/xz/xz_dec_stream.o \
       $(BUILDDIR)/xz/xz_dec_lzma2.o

DEPS = $(OBJS:.o=.d)

LIBS = $(CIRCLEHOME)/addon/fatfs/libfatfs.a \
       $(CIRCLEHOME)/addon/SDCard/libsdcard.a \
       $(CIRCLEHOME)/lib/usb/libusb.a \
       $(CIRCLEHOME)/lib/input/libinput.a \
       $(CIRCLEHOME)/lib/fs/libfs.a \
       $(CIRCLEHOME)/lib/libcircle.a

.PHONY: all clean-builddir kernel_2712.img kernel_2712.hex

all: $(TARGET).img $(TARGET).hex

include $(CIRCLEHOME)/Rules.mk

# Subleq relies on two's-complement signed 32-bit wraparound semantics.
EXTRA_FLAGS = -fwrapv -I ./src -I ./third_party/xz -MMD -MP
CFLAGS     += $(EXTRA_FLAGS)
CPPFLAGS   += $(EXTRA_FLAGS)

$(BUILDDIR)/src/%.o: src/%.cpp
	@mkdir -p $(dir $@)
	@echo "  CPP   $@"
	@$(CPP) $(CPPFLAGS) -MF $(@:.o=.d) -MT $@ -c -o $@ $<

$(BUILDDIR)/xz/%.o: third_party/xz/%.c
	@mkdir -p $(dir $@)
	@echo "  CC    $@"
	@$(CC) $(CFLAGS) $(C_STANDARD) -MF $(@:.o=.d) -MT $@ -c -o $@ $<

# Convenience phony aliases matching Circle's default target names
kernel_2712.img: $(TARGET).img
kernel_2712.hex: $(TARGET).hex

clean: clean-builddir

clean-builddir:
	@rm -rf $(BUILDDIR)

-include $(DEPS)
