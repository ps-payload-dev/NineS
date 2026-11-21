NAME    := nineS
LIB     := lib$(NAME).a

override PLATFORM := $(strip $(subst PS5,ps5,$(subst PS4,ps4,$(PLATFORM))))

ifeq ($(PLATFORM),)

SDKS := $(strip $(if $(PS4_PAYLOAD_SDK),ps4) $(if $(PS5_PAYLOAD_SDK),ps5))

.PHONY: all ps4 ps5 clean

all:
	@test -n "$(SDKS)" || { \
		echo "Neither PS4_PAYLOAD_SDK nor PS5_PAYLOAD_SDK is defined" >&2; \
		exit 1; }
	@for platform in $(SDKS); do \
		$(MAKE) --no-print-directory PLATFORM=$$platform all || exit 1; \
	done

ps4 ps5:
	@$(MAKE) --no-print-directory PLATFORM=$@ all

clean:
	rm -rf build

else ifeq ($(PLATFORM),ps4)

ifndef PS4_PAYLOAD_SDK
    $(error PS4_PAYLOAD_SDK is undefined)
endif

include $(PS4_PAYLOAD_SDK)/toolchain/orbis.mk

ARCH     := -mstackrealign

else ifeq ($(PLATFORM),ps5)

ifndef PS5_PAYLOAD_SDK
    $(error PS5_PAYLOAD_SDK is undefined)
endif

include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk

ARCH     :=

else

$(error Unknown PLATFORM '$(PLATFORM)', expected ps4 or ps5)

endif

ifneq ($(PLATFORM),)

ELFLDR_DIR ?= ../elfldr

ELFLDR_HEADER := $(firstword $(wildcard $(ELFLDR_DIR)/headers/elfldr.h $(ELFLDR_DIR)/headers/shared/elfldr.h $(ELFLDR_DIR)/shared/elfldr.h $(ELFLDR_DIR)/elfldr.h))

ifeq ($(ELFLDR_HEADER),)
    $(error elfldr.h not found in $(ELFLDR_DIR)/headers, $(ELFLDR_DIR)/shared or $(ELFLDR_DIR); set ELFLDR_DIR to an elfldr checkout)
endif

EXTRAINC := -I$(patsubst %/,%,$(dir $(ELFLDR_HEADER)))

PTRACE_DIR ?= ../lib-ptrace

PTRACE_HEADER := $(firstword $(wildcard $(PTRACE_DIR)/headers/ptrace.h $(PTRACE_DIR)/include/ptrace.h))

ifeq ($(PTRACE_HEADER),)
    $(error ptrace.h not found in $(PTRACE_DIR)/headers or $(PTRACE_DIR)/include; set PTRACE_DIR to a lib-ptrace checkout)
endif

PTRACE_INC := $(patsubst %/,%,$(dir $(PTRACE_HEADER)))

SOURCES := $(wildcard src/*.cpp)
BUILD   ?= build/$(PLATFORM)
OPT     ?= -O2
OBJECTS := $(SOURCES:src/%.cpp=$(BUILD)/%.o)
CXXFLAGS := -std=c++2b $(OPT) $(ARCH) -fPIC -fno-exceptions -fno-rtti -ffunction-sections -fdata-sections
CXXFLAGS += -Wall -Werror -Iinclude -Isrc -I$(PTRACE_INC) $(EXTRAINC) -MMD -MP $(if $(DEBUG),-g)

.PHONY: all clean

all: $(BUILD)/$(LIB)

$(BUILD)/$(LIB): $(OBJECTS)
	@mkdir -p $(dir $@)
	rm -f $@
	$(AR) rcs $@ $^

$(BUILD)/%.o: src/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

clean:
	rm -rf $(BUILD)

-include $(OBJECTS:.o=.d)

endif
