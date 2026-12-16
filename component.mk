COMPONENT_SEARCH_DIRS := $(PROJECT_DIR)/Components
COMPONENT_DEPENDS += MDNS RGBWWLed LittleFS ConfigDB ArduinoJson6 OtaNetwork
COMPONENT_DEPENDS += BootHealth

EXTENSION_SCHEMA_DIR ?= $(PROJECT_DIR)/extensions
COMPONENT_VARS += EXTENSION_SCHEMA_DIR
export EXTENSION_SCHEMA_DIR
override CONFIGDB_GEN_CMDLINE := $(PYTHON) $(PROJECT_DIR)/tools/configdb-with-extensions.py

ifneq ($(wildcard $(EXTENSION_SCHEMA_DIR)/as7341/as7341_extension.cpp),)
COMPONENT_SRCDIRS += $(EXTENSION_SCHEMA_DIR)/as7341
COMPONENT_INCDIRS += $(EXTENSION_SCHEMA_DIR)/as7341
COMPONENT_CPPFLAGS += -DHAS_AS7341_EXTENSION=1
endif
ifneq ($(wildcard $(EXTENSION_SCHEMA_DIR)/ina219/ina219_extension.cpp),)
COMPONENT_SRCDIRS += $(EXTENSION_SCHEMA_DIR)/ina219
COMPONENT_INCDIRS += $(EXTENSION_SCHEMA_DIR)/ina219
COMPONENT_CPPFLAGS += -DHAS_INA219_EXTENSION=1
endif

EVENT_MONITOR ?= 0
LED_WORKER_CORE ?=
ifeq ($(SMING_ARCH),Esp32)
ifeq ($(SMING_SOC),esp32)
LED_WORKER_CORE := 1
endif
endif
COMPONENT_VARS += LED_WORKER_CORE
ifneq ($(strip $(LED_WORKER_CORE)),)
ifneq ($(SMING_ARCH),Esp32)
$(error LED_WORKER_CORE requires Esp32)
endif
endif
ifneq ($(filter $(EVENT_MONITOR),0 1),$(EVENT_MONITOR))
$(error EVENT_MONITOR must be 0 or 1)
endif
COMPONENT_VARS += EVENT_MONITOR
COMPONENT_CPPFLAGS += -DEVENT_MONITOR=$(EVENT_MONITOR)

ifeq ($(SMING_ARCH),Esp32)
ifeq ($(SMING_SOC),esp32c3)
STATUS_DISPLAY ?= 1
else
STATUS_DISPLAY ?= 0
endif
else
STATUS_DISPLAY ?= 0
endif
ifeq ($(STATUS_DISPLAY),1)
ifeq ($(SMING_ARCH),Host)
$(error STATUS_DISPLAY requires physical hardware)
endif
ifeq ($(SMING_SOC),esp32c3)
STATUS_DISPLAY_SDA ?= 6
STATUS_DISPLAY_SCL ?= 7
else ifeq ($(SMING_SOC),esp32)
STATUS_DISPLAY_SDA ?= 15
STATUS_DISPLAY_SCL ?= 16
endif
ifeq ($(strip $(STATUS_DISPLAY_SDA)),)
$(error Set STATUS_DISPLAY_SDA to an unused GPIO)
endif
ifeq ($(strip $(STATUS_DISPLAY_SCL)),)
$(error Set STATUS_DISPLAY_SCL to an unused GPIO)
endif
STATUS_DISPLAY_ADDRESS ?= 0x3c
COMPONENT_DEPENDS += Adafruit_SSD1306
COMPONENT_VARS += STATUS_DISPLAY STATUS_DISPLAY_SDA STATUS_DISPLAY_SCL STATUS_DISPLAY_ADDRESS
COMPONENT_CPPFLAGS += -DSTATUS_DISPLAY=1 -DSTATUS_DISPLAY_SDA=$(STATUS_DISPLAY_SDA) -DSTATUS_DISPLAY_SCL=$(STATUS_DISPLAY_SCL) -DSTATUS_DISPLAY_ADDRESS=$(STATUS_DISPLAY_ADDRESS)
endif


ifndef SMING_RELEASE
COMPONENT_DEPENDS += HuffmanCodec
endif

ifeq ($(SMING_ARCH), Esp32)
ifeq ($(SMING_SOC),esp32)
    SDK_CUSTOM_CONFIG := sdkconfig.dualcore
else
    SDK_CUSTOM_CONFIG := sdkconfig.esp32
endif
    COMPONENT_DEPENDS += Esp32HardwarePwm
    # Sming doesn't export the espcoredump headers; needed to read the coredump partition.
    COMPONENT_INCDIRS += \
        $(IDF_PATH)/components/espcoredump/include \
        $(IDF_PATH)/components/espcoredump/include/port/$(if $(IDF_TARGET_ARCH_RISCV),riscv,xtensa)
endif
ifdef ARCH_HOST
    COMPONENT_DEPENDS += malloc_count
endif

# Set default number of jobs to number of available processors +2
NUM_JOBS := $(shell echo $(($(nproc) + 2)))
MAKEFLAGS += -j$(NUM_JOBS)

HWCONFIG :=Lightinator_$(SMING_ARCH)
#HWCONFIG:=debug_Esp32

#### rBoot options ####
# use rboot build mode
RBOOT_ENABLED = 1

#  enable tmp rom switching
RBOOT_RTC_ENABLED = 1

# two rom mode (where two roms sit in the same 1mb block of flash)
RBOOT_TWO_ROMS  = 0
RBOOT_BIG_FLASH = 1

ENABLE_CUSTOM_PWM = 0
#ENABLE_CUSTOM_PWM = 0

# MQTT credentials management
ifneq ("$(wildcard mqtt_pass)","")
  MQTT_CRED := $(shell cat mqtt_pass)
  MQTT_USER := $(word 1,$(subst :, ,$(MQTT_CRED)))
  MQTT_PASS := $(word 2,$(subst :, ,$(MQTT_CRED)))
  export MQTT_USER
  export MQTT_PASS
endif

//COM_SPEED = 230400
//COM_SPEED = 460800
//COM_SPEED = 921600
//COM_SPEED = 2000000
//COM_PORT=/dev/ttyUSB0
//COM_PORT=/dev/ttyACM0

ifeq ($(SMING_ARCH), Esp8266)
    $(info arch Esp8266)
    ifeq ($(strip $(COM_PORT)),)
        override COM_PORT=/dev/serial/by-id/usb-1a86_USB_Single_Serial_5647014434-if00
    endif
    ifeq ($(strip $(COM_SPEED)),)
        override COM_SPEED=921600
    endif
    $(info COM_PORT is $(COM_PORT)@$(COM_SPEED) for $(SMING_ARCH))
else ifeq ($(SMING_ARCH), Esp32)
    ifeq ($(strip $(COM_PORT)),)
        override COM_PORT=/dev/serial/by-id/usb-1a86_USB_Serial-if00-port0
    endif
    ifeq ($(strip $(COM_SPEED)),)
        override COM_SPEED=460800
    endif
    $(info COM_PORT is $(COM_PORT)@$(COM_SPEED) for $(SMING_ARCH))
endif

#CUSTOM_TARGETS += check_versions api-schema-rebuild
CUSTOM_TARGETS += check_versions

#### GIT VERSION Information #####
# This is the source tree's release line, independent of Git tags or branch names.
FIRMWARE_RELEASE_LINE := 5.1
ifndef GIT_VERSION
_BUILD_BRANCH := $(shell git rev-parse --abbrev-ref HEAD)
ifdef GITHUB_RUN_NUMBER
  GIT_VERSION = V$(FIRMWARE_RELEASE_LINE)-$(GITHUB_RUN_NUMBER)-$(_BUILD_BRANCH)
else
  # For local builds: find the nearest ancestor CI build tag (ci/<branch>/<run_number>)
  # and format as V<line>-<run>-<branch>-<hostname>-<commits_since_tag>[-dirty].
  _CI_DESC    := $(shell git describe --tags --match 'ci/*/*' --long 2>/dev/null)
  _LOCAL_HOST := $(shell hostname -s 2>/dev/null || echo local)
  ifneq ($(_CI_DESC),)
    _CI_BRANCH  := $(shell echo '$(_CI_DESC)' | sed -E 's|^ci/(.+)/[0-9]+-[0-9]+-g[0-9a-f]+$$|\1|')
    _CI_RUN     := $(shell echo '$(_CI_DESC)' | sed -E 's|^ci/.+/([0-9]+)-[0-9]+-g[0-9a-f]+$$|\1|')
    _CI_COMMITS := $(shell echo '$(_CI_DESC)' | sed 's|.*-\([0-9]*\)-g[0-9a-f]*$$|\1|')
    _DIRTY      := $(shell git diff --quiet HEAD 2>/dev/null || echo -dirty)
    GIT_VERSION  = V$(FIRMWARE_RELEASE_LINE)-$(_CI_RUN)-$(_CI_BRANCH)-$(_LOCAL_HOST)-$(_CI_COMMITS)$(_DIRTY)
  else
    GIT_VERSION = V$(FIRMWARE_RELEASE_LINE)-local-$(shell git describe --abbrev=4 --dirty --always --exclude '*')-$(_BUILD_BRANCH)
  endif
endif
endif
GIT_DATE = $(firstword $(shell git --no-pager show --date=short --format="%ad" --name-only))
SMING_GITVERSION =	$(shell git -C $(SMING_HOME)/.. describe --abbrev=4 --dirty --always --tags)"-["$(shell git -C $(SMING_HOME)/.. rev-parse --abbrev-ref HEAD)"]"
USER_CFLAGS = -DGITVERSION=\"$(GIT_VERSION)\" -DGITDATE=\"$(GIT_DATE)\" -DSMING_GITVERSION=\"$(SMING_GITVERSION)\" -DMQTT_USER=\"$(MQTT_USER)\" -DMQTT_PASS=\"$(MQTT_PASS)\"
# For ENABLE_GDB=1 sessions, control whether the target halts inside
# gdbstub_init() on boot. Default 0 (device runs freely). The VS Code debug
# tasks override this to 1 so cppdbg attaches to a halted, silent target,
# which avoids app serial output corrupting the GDB remote protocol on connect.
GDBSTUB_BREAK_ON_INIT ?= 0
USER_CFLAGS += -DGDBSTUB_BREAK_ON_INIT=$(GDBSTUB_BREAK_ON_INIT)
# Keep format-string type checking strict even when global WERROR is disabled in CI.
USER_CFLAGS += -Wformat -Werror=format
ifneq ($(strip $(LED_WORKER_CORE)),)
USER_CFLAGS += -DRGBWW_SERVICE_CORE=$(LED_WORKER_CORE)
endif
export HWPWM_SERVICE_CORE ?= $(LED_WORKER_CORE)

FADE_TIMING_DIAGNOSTICS ?= 0
COMPONENT_VARS += FADE_TIMING_DIAGNOSTICS
export HWPWM_TIMING_TRACE := $(FADE_TIMING_DIAGNOSTICS)
ifeq ($(FADE_TIMING_DIAGNOSTICS),1)
ifneq ($(SMING_ARCH),Esp32)
$(error FADE_TIMING_DIAGNOSTICS requires Esp32)
endif
USER_CFLAGS += -DFADE_TIMING_DIAGNOSTICS=1
endif
USER_CXXFLAGS += -Wformat -Werror=format
# Opt-in per-function stack-frame analysis: `make ... STACK_USAGE=1` emits a .su
# file next to every object (GCC -fstack-usage). Inert for normal builds.
ifdef STACK_USAGE
USER_CFLAGS += -fstack-usage
USER_CXXFLAGS += -fstack-usage
endif

# Esp8266 propagates USER_CFLAGS into external lwIP sources, where older GCC
# toolchains can reject -Werror=format-security even with -Wformat enabled.

ifeq ($(ENABLE_CUSTOM_HEAP),1)
USER_CFLAGS += -DAPP_UMM_HEAP=1
endif

USER_CFLAGS += -fcheck-new

# Sming's default task queue (10) is too small for this firmware: on Esp32 every
# Sming timer expiry, LEDC fade-done dispatch, websocket pump and deferred command
# shares it. A full queue silently drops timer callbacks and makes RpcCodec abort
# websocket transfers.
TASK_QUEUE_LENGTH := 32

ifeq ($(SMING_ARCH),Esp8266)
USER_CFLAGS += -DTCP_SND_BUF=2780
endif

CUSTOM_LWIP_OPTS += -DLWIP_IPV6=0 \
	       -DLWIP_IGMP=1 \
	       -DLWIP_DNS=1 \
	       -DLWIP_DHCP=1 \
	       -DMIN_TCP_MSS=512 \
	       -DPBUF_POOL_SIZE=8 \
	       -DMEMP_NUM_UDP_PCB=2 \
	       -DMEMP_NUM_TCP_PCB=5 \
	       -DMEM_LIBC_MALLOC=0 \
               -DMEMP_MEM_MALLOC=0


ifneq ($(SMING_ARCH), Esp8266)
USER_CFLAGS += -Werror=format-security
USER_CXXFLAGS += -Werror=format-security
endif
COMPONENT_CPPFLAGS += -DCONFIG_ESP_CONSOLE_USB_CDC=1


#ifdef MDNS_DEBUG
#    USER_CFLAGS += -DMDNS_DEBUG
#endif

$(info using firmware version $(GIT_VERSION))
$(info using SMING $(SMING_GITVERSION))

# include partition file for initial OTA
EXTRA_LDFLAGS := $(call Wrap,user_pre_init)
USER_CFLAGS += -DPARTITION_TABLE_OFFSET=$(PARTITION_TABLE_OFFSET)

# Host emulator only: allow each running instance to present a distinct chip
# identity (mDNS hostname/TXT id, MQTT client id, swarm self-dedup, default
# device name) via the LI_CHIP_ID environment variable. See app/host_identity.cpp.
ifeq ($(SMING_ARCH), Host)
    EXTRA_LDFLAGS += $(call Wrap,system_get_chip_id)
endif

.PHONY: check_versions
check_versions:
ifndef GIT_VERSION
	$(info no GIT_VERSION available, using unknown)
	GIT_VERSION = "unknown"
endif
ifndef GIT_DATE
	$(info no GIT_DATE available, using unknown)
	GIT_DATE = "unknown"
endif
#.PHONY: api-schema-rebuild
#api-schema-rebuild:
#	$(Q) node $(PROJECT_DIR)/tools/generate-api-schemas.mjs

# Keep browser/OpenAPI projections synchronized whenever ConfigDB C++ is rebuilt.
# configdb-rebuild: api-schema-rebuild

# ---------------------------------------------------------------------------
# Static stack-risk report
# ---------------------------------------------------------------------------
# `make stackreport` (re)builds the app with GCC -fstack-usage (via the
# STACK_USAGE toggle above) and prints a ranked per-function stack-frame risk
# report using tools/su_report.py. Because USER_CFLAGS changes when STACK_USAGE
# flips, the app sources are recompiled so fresh .su files are emitted.
# Override the number of rows with STACK_REPORT_TOP=<n>.
#
# The stack budget used for the risk bands is the per-target user-task stack:
#   Esp8266 -> 4096 (CONT_STACKSIZE), Esp32 -> 8192, Host -> large.
STACK_REPORT_TOP ?= 40
ifeq ($(SMING_ARCH),Esp8266)
    STACK_REPORT_BYTES ?= 4096
else ifeq ($(SMING_ARCH),Esp32)
    STACK_REPORT_BYTES ?= 8192
else
    STACK_REPORT_BYTES ?= 8192
endif

.PHONY: stackreport
stackreport:
	@echo "=== building $(SMING_ARCH) with -fstack-usage ==="
ifeq ($(SMING_ARCH),Esp8266)
	+$(Q) $(MAKE) --no-print-directory buildmap
endif
	+$(Q) $(MAKE) --no-print-directory STACK_USAGE=1
	@echo
	$(Q) python3 $(PROJECT_DIR)/tools/su_report.py \
		$(PROJECT_DIR)/out/$(SMING_ARCH) $(STACK_REPORT_TOP) $(STACK_REPORT_BYTES)

# ---------------------------------------------------------------------------
# Lightinator-only Sming patches
# ---------------------------------------------------------------------------
# Out-of-tree patches in docker/patches/ that must never be committed to the
# Sming fork. They are applied as uncommitted working-tree changes to the
# Sming checkout referenced by $(SMING_HOME), both locally and in the CI
# container build (docker/Dockerfile). See tools/sming-patches.sh.
.PHONY: sming-patches-apply sming-patches-check sming-patches-revert
sming-patches-apply sming-patches-check sming-patches-revert: sming-patches-%:
	$(Q) SMING_HOME=$(SMING_HOME) $(PROJECT_DIR)/tools/sming-patches.sh $*
