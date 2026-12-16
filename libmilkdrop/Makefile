#---------------------------------------------------------------------------------
# libmilkdrop: projectM 2.0.1 with Scanff's GX renderer (WiiRadio), as WiiJukebox's client/projectm.mk builds it,
# and the 547 presets WiiJukebox ships (presets.bin). Old C++, so it gets its own flags and its own archive.
#---------------------------------------------------------------------------------
.SUFFIXES:

ifeq ($(strip $(DEVKITPPC)),)
$(error "Please set DEVKITPPC in your environment. export DEVKITPPC=<path to>devkitPro/devkitPPC")
endif

include $(DEVKITPRO)/libogc2/wii_rules

# plain ar: gcc-ar needs the LTO plugin, which is not needed here
AR		:=	$(PREFIX)ar

PM		:=	projectm
PM_DIRS		:=	$(PM) $(PM)/Renderer $(PM)/MilkdropPresetFactory
PM_CPP		:=	$(foreach dir,$(PM_DIRS),$(wildcard $(dir)/*.cpp))
PM_C		:=	$(foreach dir,$(PM_DIRS),$(wildcard $(dir)/*.c)) $(PM)/Renderer/SOIL/stb_image_aug.c
OFILES		:=	$(patsubst %.cpp,build/%.o,$(PM_CPP)) $(patsubst %.c,build/%.o,$(PM_C)) \
			build/milkdrop.o build/presets_blob.o
DEPENDS		:=	$(OFILES:.o=.d)

PM_INCLUDES	:=	-I$(PM) -I$(PM)/Renderer -I$(PM)/MilkdropPresetFactory -I$(PM)/Renderer/SOIL -I$(PM)/omptl \
			-I$(LIBOGC_INC) -I$(LIBOGC_INC)/ogc -I$(LIBOGC_INC)/ogc/machine -I$(PORTLIBS_PATH)/ppc/include
# -fsigned-char: the preset parser checks chars against EOF (-1), and PowerPC's char is unsigned
PM_FLAGS	:=	-O2 -g -fsigned-char $(MACHDEP) -D_WII_ -DPROJECTM_PREFIX=\"\" -DDATADIR_PATH=\"\" \
			-DDISABLE_NATIVE_PRESETS $(PM_INCLUDES) -MMD -MP

TARGET		:=	lib/libmilkdrop.a

.PHONY: all clean

all: $(TARGET)

$(TARGET): $(OFILES)
	@mkdir -p lib
	@echo archiving ... $(notdir $@)
	@rm -f $@
	@$(AR) -rcs $@ $^

# GNU C++98, so upstream's std::auto_ptr and istream comparisons build unchanged
build/$(PM)/%.o: $(PM)/%.cpp
	@mkdir -p $(dir $@)
	@echo $(notdir $<)
	@$(CXX) -std=gnu++98 -w $(PM_FLAGS) -c $< -o $@

build/$(PM)/%.o: $(PM)/%.c
	@mkdir -p $(dir $@)
	@echo $(notdir $<)
	@$(CC) -std=gnu11 -w $(PM_FLAGS) -c $< -o $@

build/milkdrop.o: milkdrop.cpp include/milkdrop.h
	@mkdir -p build
	@echo $(notdir $<)
	@$(CXX) -std=gnu++11 -Wall -Wno-deprecated-declarations $(PM_FLAGS) -Iinclude -c $< -o $@

build/presets_blob.o: presets_blob.c presets.bin
	@mkdir -p build
	@echo $(notdir $<)
	@$(CC) $(MACHDEP) -DPRESETS_BIN='"$(CURDIR)/presets.bin"' -c $< -o $@

clean:
	@rm -rf build lib

-include $(DEPENDS)
