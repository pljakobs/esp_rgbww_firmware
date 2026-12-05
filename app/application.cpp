/**
 * @file
 * @author  Patrick Jahns http://github.com/patrickjahns
 * 			Peter Jakobs http://github.com/pljakobs
 *
 * @section LICENSE
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 3 of
 * the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of<
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * General Public License for more details at
 * https://www.gnu.org/copyleft/gpl.html
 *
 * @section DESCRIPTION
 *
 *
 */

#include <RGBWWCtrl.h>
#include <Ota/Upgrader.h>
#include <RGBWWLed/RGBWWLed.h>
#include <SmingCore.h>
#include <Storage/SysMem.h>
#include <Storage/ProgMem.h>
#include <Storage/Debug.h>
#include <Data/Stream/FileStream.h>
#include <JSON/StreamingParser.h>
#include <VersionListener.h>
#include <FlashString/Stream.hpp>
#include <configbackup.h>
#include <fileMap.h>
#include <apihandler.h>
#include <Wire.h>
#include "EventQueueMonitor.h"
#include <CallbackTiming.h>
#ifdef ARCH_ESP32
#include <driver/gpio.h>
#include <esp_core_dump.h>
#include <esp_partition.h>
#endif
#if defined(ESP8266)
  #include <osapi.h>
#endif
#if ARCH_HOST
	#include <malloc_count.h>
#endif
#if defined(ARCH_ESP8266) && defined(APP_UMM_HEAP)
extern "C" {
#include <umm_malloc_cfg.h>
}
#endif


#ifdef RSYSLOG
#ifndef SMING_RELEASE
#include <MultiOutputStream.h>
#include <udpSyslogStream.h>
#endif
#endif

#if ARCH_ESP8266
#define PART0 "lfs0"
#elif ARCH_ESP32
#define PART0 "factory"
#endif

IMPORT_FSTR_LOCAL(soc_pins_defaults, PROJECT_DIR "/soc-pins.json");
IMPORT_FSTR_LOCAL(hardware_catalog, PROJECT_DIR "/hardware-catalog.json.gz");
IMPORT_FSTR_LOCAL(hardware_catalog_version, PROJECT_DIR "/hardware-catalog.version");

#if defined(ARCH_ESP8266) && !defined(SMING_RELEASE)
#include <Platform/OsMessageInterceptor.h>

static OsMessageInterceptor osMessageInterceptor;

/**
 * @brief See if the OS debug message is something we're interested in.
 * @param msg
 * @retval bool true if we want to report this
 */
static bool __noinline parseOsMessage(OsMessage& msg)
{
	m_printf(_F("[OS] %s\r\n"), msg.getBuffer());
	if(msg.startsWith(_F("E:M "))) {
		Serial.println(_F("** OS Memory Error **"));
		return true;
	}
	if(msg.contains(_F(" assert "))) {
		Serial.println(_F("** OS Assert **"));
		return true;
	}
	if(msg.contains(_F("vPortFree"))) {
		Serial.println(_F("** vPortFree **"));
		return true;
	}
	return false;
}

/**
 * @brief Called when the OS outputs a debug message using os_printf, etc.
 * @param msg The message
 */
static void onOsMessage(OsMessage& msg)
{
	// Note: We do the check in a separate function to avoid messing up the stack pointer
	if(parseOsMessage(msg)) {
		if(gdb_present() == eGDB_Attached) {
			gdb_do_break();
		} else {
			//#ifdef ARCH_ESP8266
			register uint32_t sp __asm__("a1");
			debug_print_stack(sp + 0x10, 0x3fffffb0);
			//#endif
		}
	}
}
#endif

#ifdef ARCH_ESP8266
extern "C" {

	uint32_t __stack_chk_guard = 0x00000a0d; // Canary reference value

	void __attribute__((noreturn)) __stack_chk_fail(void) {
	    // Custom stack overflow handling
	    os_printf("FATAL: Stack protection canary check failed!\n");
	    system_restart();
	    while (1) {} // Hold until hardware WDT triggers if reset fails
	}

}
#endif

#ifdef ARCH_ESP8266

// include partition file  and rboot for initial OTA
namespace
{
// Note: This file won't exist on initial build!
#if defined(SMING_RELEASE)
// release build, pull release partition table
IMPORT_FSTR(partitionTableData, PROJECT_DIR "/out/Esp8266/release/firmware/partitions.bin")
#else
IMPORT_FSTR(partitionTableData, PROJECT_DIR "/out/Esp8266/debug/firmware/partitions.bin")
#endif
} // namespace

extern "C" void __wrap_user_pre_init(void)
{
	static_assert(PARTITION_TABLE_OFFSET == 0x3fa000, "Bad PTO");
	Storage::initialize();
	auto& flash = *Storage::spiFlash;
	if(!flash.partitions()) {
		{
			LOAD_FSTR(data, partitionTableData)
			flash.erase_range(PARTITION_TABLE_OFFSET, flash.getBlockSize());
			flash.write(PARTITION_TABLE_OFFSET, data, partitionTableData.size());
			flash.loadPartitions(PARTITION_TABLE_OFFSET);
		}
	}

	extern void __real_user_pre_init(void);
	__real_user_pre_init();
}

#endif // ARCH_ESP8266

#if defined(ARCH_ESP8266) || defined(ARCH_ESP32)
// ─── Crash-dump capture ──────────────────────────────────────────────────────
// ESP8266: captured by custom_crash_callback into RTC user memory (below).
// ESP32:   the IDF panic handler writes an ELF core dump to the "coredump"
//          partition; readCrashDump() condenses its summary into this struct.
//
// ESP8266 RTC user area: slots 64-127, each 4 bytes → 256 bytes total.
// RTC user area: slots 64-127, each 4 bytes → 256 bytes total.
// Layout: magic(4) + reason(4) + exccause(4) + epc1(4) + epc2(4) + epc3(4)
//         + excvaddr(4) + depc(4) + stackBase(4) + stackCount(4)
//         + stackWords[53](212) = 256 bytes exactly
// Output format is compatible with Sming decode-stacktrace.py.


struct CrashDump {
	uint32_t magic;
	uint32_t reason;
	uint32_t exccause;
	uint32_t epc1, epc2, epc3;
	uint32_t excvaddr, depc;
	uint32_t stackBase;
	uint32_t stackCount;
	uint32_t stackWords[CRASH_STACK_WORDS];
};
static_assert(sizeof(CrashDump) == (CRASH_STACK_WORDS + CRASH_METADATA_WORDS) * sizeof(uint32_t), "CrashDump must fit safely into the defined memory range");

static CrashDump g_crashDump;
static bool g_crashDumpValid = false;
static bool g_crashTelemetryPending = false;
#endif

#ifdef ARCH_ESP8266
// Overrides the weak alias in crash_handler.c — runs before the reset.
// Keep it minimal: only SDK primitive writes are safe here.
extern "C" void custom_crash_callback(struct rst_info* ri, uint32_t stack, uint32_t stack_end)
{
    CrashDump dump{};
    dump.reason   = ri->reason;
    dump.exccause = ri->exccause;
    dump.epc1     = ri->epc1;
    dump.epc2     = ri->epc2;
    dump.epc3     = ri->epc3;
    dump.excvaddr = ri->excvaddr;
    dump.depc     = ri->depc;
    dump.stackBase = stack;

    // Check if the stack pointer is within valid ESP8266 DRAM bounds
    if (stack >= 0x3FFE8000u && stack < 0x40000000u) {
        dump.magic = CRASH_RTC_MAGIC;

        uint32_t count = 0;
        for (uint32_t addr = stack; addr < stack_end && count < CRASH_STACK_WORDS; addr += 4) {
            dump.stackWords[count++] = *reinterpret_cast<const uint32_t*>(addr);
        }
        dump.stackCount = count;
    } else {
        // Stack pointer is out-of-bounds (Stack Overflow / Corruption)
        dump.magic = CRASH_RTC_MAGIC_OVERFLOW;
        dump.stackCount = 0; // Skip reading invalid memory to avoid nested exception
    }

    system_rtc_mem_write(CRASH_RTC_SLOT, &dump, sizeof(dump));
}

#endif // ARCH_ESP8266

// ─── Crash-loop rollback guard ───────────────────────────────────────────────
// If the firmware crash-reboots repeatedly in quick succession we assume the
// running ROM is broken and boot the other slot instead. The counters live in
// memory that survives a reset (RTC on ESP8266/ESP32) but is cleared by a real
// power-cycle, so pulling the plug always yields a clean slate.
//
//  - CRASHLOOP_THRESHOLD consecutive unexpected reboots -> switch to the other ROM
//    ("unexpected" = anything that isn't a deliberate software restart or a
//    deep-sleep wake; reset-reason codes are too unreliable on the ESP8266 to
//    tell a real crash apart from a hang/brown-out, so we count them all).
//  - counters are cleared once the firmware has run for CRASHLOOP_HEALTHY_MS
//    without rebooting (Application::markFirmwareHealthy), which is what enforces
//    the "within x seconds" window.
//  - at most CRASHLOOP_MAX_SWITCHES automatic switches per episode, so two broken
//    ROMs don't ping-pong forever (the device then just keeps rebooting in place
//    until it is power-cycled, re-flashed, or OTA'd to a known-good build).
//


struct CrashLoopGuard {
	uint32_t magic;
	uint16_t bootCount;   // consecutive unexpected reboots (not a deliberate restart)
	uint16_t switchCount; // automatic ROM switches this episode
};

#if defined(ARCH_ESP8266)
// RTC user memory blocks: the crash dump uses 64-127 and rboot uses 64, so the
// upper half (128-191) of the 512-byte user area is free for the guard.
static CrashLoopGuard loadCrashGuard()
{
	CrashLoopGuard g{};
	system_rtc_mem_read(CRASHLOOP_RTC_SLOT, &g, sizeof(g));
	return g;
}
static void saveCrashGuard(const CrashLoopGuard& g)
{
	system_rtc_mem_write(CRASHLOOP_RTC_SLOT, &g, sizeof(g));
}
#elif defined(ARCH_ESP32)
#include <esp_attr.h>
// RTC slow memory: retained across software/watchdog/panic resets, but holds
// garbage after a power-on/brown-out (hence the magic check below).
static RTC_NOINIT_ATTR CrashLoopGuard rtcCrashGuard;
static CrashLoopGuard loadCrashGuard()
{
	return rtcCrashGuard;
}
static void saveCrashGuard(const CrashLoopGuard& g)
{
	rtcCrashGuard = g;
}
#else
// Host / other: no persistence across resets (fine for emulator testing).
static CrashLoopGuard hostCrashGuard{};
static CrashLoopGuard loadCrashGuard()
{
	return hostCrashGuard;
}
static void saveCrashGuard(const CrashLoopGuard& g)
{
	hostCrashGuard = g;
}
#endif

Application app;

#if !(defined SMING_RELEASE) && (defined RSYSLOG)
MultiOutputStream debugStream;

size_t debugStreamOutputCallback(const char* buffer, unsigned int length)
{
	return debugStream.write((const uint8_t*)buffer, length);
}
#endif


#ifdef ARCH_HOST
// Prevent the compiler from inlining so the symbol remains in the binary
extern "C" __attribute__((noinline)) void allocateHeapHog(size_t take) {
    static uint8_t* heapHog = nullptr;
    heapHog = static_cast<uint8_t*>(malloc(take));
    asm volatile("" : : "g"(heapHog) : "memory");
    if (heapHog) {
        memset(heapHog, 0xA5, take);
        asm volatile("" : : : "memory");
    }
}

#endif

void onReady()
{
	#ifdef ARCH_HOST
	cdebug_i(APPLICATION, "onReady: Host heap is not capped to the ESP8266 allocation budget; free heap: %u",
			 unsigned(system_get_free_heap_size()));
	#endif
	//System.setCpuFrequencye(CF_160MHz);
	cdebug_i(APPLICATION, "onReady: " ANSI_COLOR_BLUE "getting reset info from rtc" ANSI_COLOR_RESET);
	app.rtc_info = system_get_rst_info();
	cdebug_i(APPLICATION, "onReady: " ANSI_COLOR_BLUE "Reboot reason: " ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE ", exccause: " ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, app.rtc_info->reason, app.rtc_info->exccause);

#if defined(ARCH_ESP8266) || defined(ARCH_ESP32)
	app.readCrashDump();
#endif
#ifdef ARCH_ESP8266
#ifndef SMING_RELEASE
	osMessageInterceptor.begin(onOsMessage);
	cdebug_i(APPLICATION, "onReady: " ANSI_COLOR_BLUE "starting os message interceptor" ANSI_COLOR_RESET);
#endif
#endif

	// Crash-loop rollback: may switch ROM and restart before we bring anything up.
	app.checkCrashLoop();

#ifdef ARCH_ESP32
	esp_wifi_set_ps (WIFI_PS_NONE);
#endif
#if !(defined SMING_RELEASE) && (defined RSYSLOG)
	Serial.systemDebugOutput(false); // disable direct Serial hook; output now goes through debugStreamOutputCallback only
	auto oldCallback = m_setPuts(&debugStreamOutputCallback);
	debugStream.addStream(&Serial, false);
	debugStream.addStream(&app.udpSyslogStream, false);
#endif

	// seperated application init
	app.init();

	// Run Services on system ready
	//System.onReady(SystemReadyDelegate(&Application::startServices, &app));
	app.startServices();
}

// Sming Framework INIT method - called during boot
void init(){

	// use the JTAG-USB serial for debug output if available
	#ifdef UART_ID_SERIAL_USB_JTAG
        //Serial.setPort(UART_ID_SERIAL_USB_JTAG);
    #endif
	Serial.begin(SERIAL_BAUD_RATE);

	Serial.systemDebugOutput(true);

	delay(500);
	Serial.setTxBufferSize(512);
	Serial.setTxWait(false); // Make sure debug output doesn't stall
	Serial.systemDebugOutput(true);

	// System.setCpuFrequency(CpuCycleClockFast::cpuFrequency());
	cdebug_i(APPLICATION, "init: " ANSI_COLOR_BLUE "Available heap: " ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE "\r\n" ANSI_COLOR_RESET, app.getFreeHeapSize());
	cdebug_i(APPLICATION, "init: " ANSI_COLOR_BLUE "===starting cpu profiling===" ANSI_COLOR_RESET);
	onReady(); // this is just in preparation for cpu profiling
}

int32_t getVersion(IDataSourceStream& input)
{
	JSON::VersionListener listener;
	JSON::StaticStreamingParser<128> parser(&listener);
	auto status = parser.parse(input);
	if (listener.hasVersion())
	{
		input.seekFrom(0, SeekOrigin::Start); // rewind to leave the stream in the same state
		return listener.getVersion();
	}
	return -1;
}

Application::~Application()
{
	rgbwwctrl.shutdown();
	_buttonPollTimer.stop();
	_resetPinTimer.stop();
	if(pNtpclient != nullptr) {
		delete pNtpclient;
		pNtpclient = nullptr;
	}
}

void Application::uptimeCounter()
{
	++_uptimeSeconds;
	if (+_uptimeSeconds % 600 < 10) { // every 10 minutes
		_minimumHeap10min = system_get_free_heap_size();
		_HeapLowErr10min = 0;
	}

}

void Application::checkRam()
{
	CALLBACK_TIMING_SCOPE(timing, RuntimeInfo);
	// generate and send memory update to fronend
	{
		size_t freeHeap;
		size_t maxBlock;
		unsigned frag;
		{
			CALLBACK_TIMING_SCOPE(collectTiming, RuntimeCollect);
			freeHeap = getFreeHeapSize();
			maxBlock = getMaxFreeBlockSize();
			if(maxBlock < _minMaxFreeBlock) {
				_minMaxFreeBlock = maxBlock;
			}
			frag = freeHeap > 0 ? 100 - unsigned((uint64_t)maxBlock * 100 / freeHeap) : 0;
		}
		cdebug_i(APPLICATION, "Application::checkRam: " ANSI_COLOR_BLUE "Free heap: " ANSI_COLOR_CYAN "%u" ANSI_COLOR_BLUE ", max block: " ANSI_COLOR_CYAN "%u" ANSI_COLOR_BLUE " (min " ANSI_COLOR_CYAN "%u" ANSI_COLOR_BLUE "), frag: " ANSI_COLOR_CYAN "%u%%" ANSI_COLOR_BLUE ", uptime: " ANSI_COLOR_CYAN "%u" ANSI_COLOR_RESET,
				(unsigned)freeHeap, (unsigned)maxBlock, (unsigned)_minMaxFreeBlock, frag, (unsigned)(millis() / 1000));
		if(!webserver.hasRuntimeInfoSubscribers()) {
			return;
		}
		String runtimeNotification;
		bool rendered;
		{
			CALLBACK_TIMING_SCOPE(jsonTiming, RuntimeJson);
			auto& codec = rpcCodec();
			Jsonrpc::Root root(codec.db());
			if(auto update = root.update()){
				auto runtimeInfo = update.toRuntimeInfo();
				runtimeInfo.setUptime(_uptimeSeconds );
				runtimeInfo.setHeapFree(freeHeap);
				runtimeInfo.setMinfreeHeapRuntime(_minimumHeapUptime);
				runtimeInfo.setMinfreeHeap10min(_minimumHeap10min);
				runtimeInfo.setHeapLowErrUptime(_HeapLowErrUptime);
				runtimeInfo.setHeapLowErr10min(_HeapLowErr10min);
				runtimeInfo.setMaxFreeBlock(maxBlock);
				runtimeInfo.setFragmentation(frag);
				runtimeInfo.setActiveConnections(webserver.getWebsocketConnectionCount());
			}
			rendered = codec.render({0, JsonRPC::Message::Kind::notification, F("runtime_info")},
									root.asRuntimeInfo(), runtimeNotification);
		}
		if(rendered) {
			cdebug_i(APPLICATION, "Application::checkRam: " ANSI_COLOR_GREEN "runtime info rendered successfully" ANSI_COLOR_RESET);
			CALLBACK_TIMING_SCOPE(enqueueTiming, RuntimeEnqueue);
			webserver.wsSendRuntimeInfo(runtimeNotification.c_str(), runtimeNotification.length());
		} else {
			cdebug_e(APPLICATION, "Application::checkRam: " ANSI_COLOR_RED "runtime info render failed, skipping tick" ANSI_COLOR_RESET);
		}

	}
}

void Application::sendTelemetry()
{
	CALLBACK_TIMING_SCOPE(timing, Telemetry);
	if(!telemetryClient.canPublishStats()) {
		return;
	}
	// generate and send telemetry
	{
		const uint32_t freeHeap = getFreeHeapSize();
		const uint32_t rebootReason = app.rtc_info->reason;
		AppConfig::Network::Telemetry telemetryCfg(*cfg);
		auto& codec = rpcCodec();
		Jsonrpc::Root root(codec.db());
		if(auto update = root.update()) {
			auto telemetry = update.toTelemetryParams();
			telemetry.setId(system_get_chip_id());
			telemetry.setTime(time(nullptr));
			telemetry.setUptime(_uptimeSeconds);
			telemetry.setIp(WifiStation.getIP().toString());
			telemetry.setFreeHeap(freeHeap);
			telemetry.setMinHeapRuntime(_minimumHeapUptime);
			telemetry.setMinHeap10min(_minimumHeap10min);
			telemetry.setHeapLowErrUptime(_HeapLowErrUptime);
			telemetry.setHeapLowErr10min(_HeapLowErr10min);
			telemetry.setFirmware(fw_git_version);
			telemetry.setBuild(BUILD_TYPE);
			telemetry.setSoc(SOC);
			telemetry.setNeighbours(app.controllers->getVisibleCount());
			telemetry.reboot.setNumber(telemetryCfg.getNumReboots());
			telemetry.reboot.setReason(rebootReason);
			telemetry.reboot.setExccause(app.rtc_info->exccause);
			telemetry.reboot.setEpc1(app.rtc_info->epc1);
			telemetry.reboot.setEpc2(app.rtc_info->epc2);
			telemetry.reboot.setEpc3(app.rtc_info->epc3);
			telemetry.reboot.setExcvaddr(app.rtc_info->excvaddr);
			telemetry.reboot.setDepc(app.rtc_info->depc);
				#if defined(ARCH_ESP8266) || defined(ARCH_ESP32)
			telemetry.reboot.stackWords.clear();
			telemetry.reboot.resetStackBase();
			telemetry.reboot.resetStackCount();
			if(g_crashTelemetryPending) {
				#ifdef ARCH_ESP32
				// rst_info carries no exception registers on ESP32; use the core dump instead.
				telemetry.reboot.setExccause(g_crashDump.exccause);
				telemetry.reboot.setEpc1(g_crashDump.epc1);
				telemetry.reboot.setEpc2(g_crashDump.epc2);
				telemetry.reboot.setEpc3(g_crashDump.epc3);
				telemetry.reboot.setExcvaddr(g_crashDump.excvaddr);
				telemetry.reboot.setDepc(g_crashDump.depc);
				#endif
				const uint32_t stackCount = g_crashDump.stackCount > CRASH_STACK_WORDS ? CRASH_STACK_WORDS : g_crashDump.stackCount;
				telemetry.reboot.setStackBase(g_crashDump.stackBase);
				telemetry.reboot.setStackCount(stackCount);
				for(uint32_t i = 0; i < stackCount; ++i) {
					telemetry.reboot.stackWords.addItem(g_crashDump.stackWords[i]);
				}
			}
				#endif
			telemetry.mDNS.setReceived(_mDNS_received);
			telemetry.mDNS.setReplies(_mDNS_replies);
		}
		String telemetryPayload;
		if(!codec.renderPayload(root.asTelemetryParams(), telemetryPayload)) {
			cdebug_e(APPLICATION, "Application::sendTelemetry: " ANSI_COLOR_RED "checkRam: telemetry render failed, skipping tick" ANSI_COLOR_RESET);
			return;
		}

		const bool published = telemetryClient.stat(telemetryPayload);
		if (!published)
		{
			cdebug_i(APPLICATION, "Application::sendTelemetry: " ANSI_COLOR_BLUE "Failed to publish monitor data to telemetry MQTT" ANSI_COLOR_RESET);
			/*
			if (!telemetryClient.isRunning()){
				debug_i(ANSI_COLOR_BLUE "restarting telemetry MQTT client" ANSI_COLOR_RESET);
				telemetryClient.reconnect();
			}
			*/
		} else {
				#if defined(ARCH_ESP8266) || defined(ARCH_ESP32)
			g_crashTelemetryPending = false;
				#endif
		}
	}

	if (app.rtc_info->reason!= 0 && !_reboot_reported){
		cdebug_i(APPLICATION, "Application::sendTelemetry: " ANSI_COLOR_BLUE "Reboot reason: " ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE ", exccause: " ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, app.rtc_info->reason, app.rtc_info->exccause);
		_reboot_reported=true;
		AppConfig::Network::Telemetry telemetryCfg(*cfg);
		auto reboots=telemetryCfg.getNumReboots();
		if(auto telemetryUpdate = telemetryCfg.update()){
			telemetryUpdate.setNumReboots(reboots+1);
		}
	}
}

size_t Application::getFreeHeapSize(){
	size_t fh = system_get_free_heap_size();
	if (fh<_minimumHeapUptime ) _minimumHeapUptime=fh;
	if (fh<_minimumHeap10min) _minimumHeap10min=fh;

	return fh;
}

size_t Application::getMaxFreeBlockSize()
{
#if defined(ARCH_ESP8266) && defined(APP_UMM_HEAP)
	umm_info(nullptr, 0);
	const size_t blocks = ummHeapInfo.maxFreeContiguousBlocks;
	// umm blocks are 8 bytes; one block's 4-byte header isn't usable payload.
	return blocks > 0 ? blocks * 8 - 4 : 0;
#else
#ifdef ARCH_ESP8266
	// Failed probes make the SDK print "E:M", which the OS message interceptor treats as an error.
	const uint8_t osPrint = system_get_os_print();
	system_set_os_print(0);
#endif
	size_t lo = 0;
	size_t hi = system_get_free_heap_size() + 1;
	while(hi - lo > 16) {
		const size_t mid = lo + (hi - lo) / 2;
		if(void* p = malloc(mid)) {
			free(p);
			lo = mid;
		} else {
			hi = mid;
		}
	}
#ifdef ARCH_ESP8266
	system_set_os_print(osPrint);
#endif
	return lo;
#endif
}

bool Application::checkHeap( uint32_t minHeap)
{
	uint32_t fh = getFreeHeapSize();
	if (fh<6000)
	{
		// minimize heap usage by increasing the minHeap threshold when we're critical anyway. This should preserve some heap for receive packet buffers and thus improve stability
		minHeap=minHeap*1.5;
	}
	if(fh<minHeap){
		_HeapLowErrUptime++;
		_HeapLowErr10min++;
		return false;
	}
	return true;
}

namespace
{
bool copyFstrToFile(FSTR::Stream& source, const String& destinationPath)
{
	File destination;
	if(!destination.open(destinationPath, File::CreateNewAlways | File::WriteOnly)) {
		return false;
	}
	char buffer[256];
	bool success = true;
	while(source.available()) {
		const int count = source.readBytes(buffer, sizeof(buffer));
		if(count <= 0 || destination.write(buffer, count) != size_t(count)) {
			success = false;
			break;
		}
	}
	destination.close();
	return success;
}

uint32_t getCatalogSeedVersion()
{
	FSTR::Stream versionStream(hardware_catalog_version);
	char version[16]{};
	versionStream.readBytes(version, sizeof(version) - 1);
	return String(version).toInt();
}

bool isGzipFile(const String& path)
{
	FileStream file;
	if(!file.open(path, File::ReadOnly)) {
		return false;
	}
	uint8_t header[2]{};
	const bool valid = file.readBytes(reinterpret_cast<char*>(header), sizeof(header)) == sizeof(header) &&
		header[0] == 0x1f && header[1] == 0x8b;
	file.close();
	return valid;
}

bool seedHardwareCatalog()
{
	static const String catalogPath = F("hardware-catalog.json.gz");
	static const String versionPath = F("hardware-catalog.version");
	const uint32_t seedVersion = getCatalogSeedVersion();
	const String installedVersionText = fileGetContent(versionPath);
	const uint32_t installedVersion = installedVersionText.toInt();
	if(seedVersion == 0) {
		return false;
	}
	if(fileExist(catalogPath) && installedVersion >= seedVersion && isGzipFile(catalogPath)) {
		return true;
	}
	FSTR::Stream catalogStream(hardware_catalog);
	if(!copyFstrToFile(catalogStream, catalogPath)) {
		return false;
	}
	return fileSetContent(versionPath, String(seedVersion)) >= 0;
}

/*
 * webapp used to live in the root app-config store; it is now its own store.
 * ConfigDB resets a whole store to defaults on any unknown key, so the old
 * section must be moved out of _root.json before the database first loads it.
 */
void migrateWebappStore()
{
	const String rootPath = F(configDB_PATH "/_root.json");
	String content = fileGetContent(rootPath);
	if(content.indexOf(F("\"webapp\"")) < 0) {
		return;
	}

	DynamicJsonDocument doc(content.length() * 2);
	if(doc.capacity() == 0) {
		cdebug_e(APPLICATION, "migrateWebappStore: " ANSI_COLOR_RED "out of memory, leaving %s untouched" ANSI_COLOR_RESET, rootPath.c_str());
		return;
	}
	if(deserializeJson(doc, content)) {
		cdebug_e(APPLICATION, "migrateWebappStore: " ANSI_COLOR_RED "cannot parse %s, leaving it to ConfigDB" ANSI_COLOR_RESET, rootPath.c_str());
		return;
	}
	content = nullptr;

	JsonVariant webapp = doc[F("webapp")];
	if(webapp.is<JsonObject>()) {
		String webappJson;
		if(serializeJson(webapp, webappJson) == 0 || fileSetContent(F(configDB_PATH "/webapp.json"), webappJson) < 0) {
			cdebug_e(APPLICATION, "migrateWebappStore: " ANSI_COLOR_RED "failed to write webapp.json, leaving %s untouched" ANSI_COLOR_RESET, rootPath.c_str());
			return;
		}
	}

	doc.remove(F("webapp"));
	String rootJson;
	serializeJson(doc, rootJson);
	fileSetContent(rootPath, rootJson);
	cdebug_i(APPLICATION, "migrateWebappStore: " ANSI_COLOR_BLUE "moved webapp section to its own store" ANSI_COLOR_RESET);
}

/*
 * Firmware before the HA-MQTT removal (parked in deprecated/HA-mqtt) stored a
 * network.mqtt.homeassistant object. ConfigDB resets a whole store to
 * defaults on any unknown key (see migrateWebappStore above), which would
 * wipe MQTT credentials, IP and AP settings on upgrade, so strip just that
 * object before the database first loads.
 *
 * Returns true when the network store is safe for ConfigDB to load (legacy
 * key absent or successfully stripped). The original file is parked at
 * network.json.bak before anything is rewritten, so on any failure
 * (allocation, parse, serialization, rewrite) network.json is left absent
 * and ConfigDB starts from defaults for this boot instead of destroying the
 * stored settings. The rewrite only counts as successful - and the backup
 * is only deleted - when the serialized length matches measureJson() and
 * the file write reports exactly that many bytes.
 *
 * A backup left by a failed earlier attempt stays authoritative until the
 * user deliberately saves network settings via /config: that save handler
 * deletes the stale backup (see ApplicationWebserver::onConfig), making
 * "backup absent" the signal that the current store wins. While the backup
 * exists it is restored over whatever network.json holds, because a valid
 * current file mid-recovery proves nothing - booting on defaults already
 * auto-persists the store (e.g. network.mdns is written from
 * AppWIFI::_STAConnected). Losing manual mid-recovery edits to the original
 * settings is acceptable; losing the original settings to such an
 * auto-write is not. The backup itself is never overwritten or deleted on
 * any failure path, only after a verified successful rewrite.
 */
bool migrateLegacyHaMqttConfig()
{
	const String networkPath = F(configDB_PATH "/network.json");
	const String backupPath = F(configDB_PATH "/network.json.bak");

	String content = fileGetContent(networkPath);

	if(fileExist(backupPath)) {
		// Mid-recovery: discard the defaults-based (or corrupt) current
		// store and restore the backup; a deliberate /config network save
		// would have deleted the backup already.
		fileDelete(networkPath);
		if(fileRename(backupPath, networkPath) < 0) {
			// network.json is gone, so neither a legacy key nor a corrupt
			// file can reach ConfigDB; the intact backup is retried next
			// boot while this boot runs on defaults.
			cdebug_e(APPLICATION, "migrateLegacyHaMqttConfig: " ANSI_COLOR_RED "cannot restore %s, retrying next boot" ANSI_COLOR_RESET, backupPath.c_str());
			return false;
		}
		content = fileGetContent(networkPath);
	}

	if(content.indexOf(F("\"homeassistant\"")) < 0) {
		return true;
	}

	// Park the original before any destructive step. From here on the
	// legacy store is out of ConfigDB's load path, so a failed attempt can
	// never trigger the unknown-key reset.
	if(fileRename(networkPath, backupPath) < 0) {
		// Filesystem refuses even a rename; a ConfigDB reset is then just
		// as unlikely to persist, so leave the store untouched on disk.
		cdebug_e(APPLICATION, "migrateLegacyHaMqttConfig: " ANSI_COLOR_RED "cannot park %s, filesystem not writable?" ANSI_COLOR_RESET, networkPath.c_str());
		return false;
	}

	DynamicJsonDocument doc(content.length() * 2);
	if(doc.capacity() == 0) {
		cdebug_e(APPLICATION, "migrateLegacyHaMqttConfig: " ANSI_COLOR_RED "out of memory, retrying next boot" ANSI_COLOR_RESET);
		return false;
	}
	if(deserializeJson(doc, content)) {
		cdebug_e(APPLICATION, "migrateLegacyHaMqttConfig: " ANSI_COLOR_RED "cannot parse %s, original kept at %s" ANSI_COLOR_RESET, networkPath.c_str(), backupPath.c_str());
		return false;
	}
	content = nullptr;

	JsonVariant mqtt = doc[F("mqtt")];
	if(mqtt.is<JsonObject>()) {
		mqtt.as<JsonObject>().remove(F("homeassistant"));
	}

	String networkJson;
	const size_t expectedLength = measureJson(doc);
	// Guard against String running out of memory mid-serialization: a
	// truncated document would otherwise replace the only intact store.
	if(serializeJson(doc, networkJson) != expectedLength || networkJson.length() != expectedLength) {
		cdebug_e(APPLICATION, "migrateLegacyHaMqttConfig: " ANSI_COLOR_RED "serialization truncated, retrying next boot" ANSI_COLOR_RESET);
		return false;
	}
	if(fileSetContent(networkPath, networkJson) != int(expectedLength)) {
		// Remove a possibly truncated write; the backup is retried next boot.
		fileDelete(networkPath);
		cdebug_e(APPLICATION, "migrateLegacyHaMqttConfig: " ANSI_COLOR_RED "failed to rewrite %s, retrying next boot" ANSI_COLOR_RESET, networkPath.c_str());
		return false;
	}

	fileDelete(backupPath);
	cdebug_i(APPLICATION, "migrateLegacyHaMqttConfig: " ANSI_COLOR_BLUE "removed legacy mqtt.homeassistant object from network store" ANSI_COLOR_RESET);
	return true;
}
} // namespace

void Application::init()
{
	cdebug_i(APPLICATION, "Application::init: " ANSI_COLOR_BLUE "ESP RGBWW Controller Version " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "\r\n" ANSI_COLOR_RESET, fw_git_version);
	cdebug_i(APPLICATION, "Application::init: " ANSI_COLOR_BLUE "Sming Version: " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "\r\n" ANSI_COLOR_RESET, sming_git_version);

	cdebug_i(APPLICATION, "Application::init: " ANSI_COLOR_BLUE "Platform: " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "\r\n" ANSI_COLOR_RESET, SOC);

#if defined(ARCH_ESP8266) //|| defined(ESP32)
	/*
    * verify for new partition layout
    */
	cdebug_i(APPLICATION, "Application::init: " ANSI_COLOR_BLUE "application init, \nspiffs0 found: " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "\nspiffs1 found: " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "\nlfs1 found: " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "\nlfs1 found: " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE " " ANSI_COLOR_RESET,
			Storage::findPartition(F("spiffs0")) ? F("true") : F("false"),
			Storage::findPartition(F("spiffs1")) ? F("true") : F("false"),
			Storage::findPartition(PART0) ? F("true") : F("false"),
			Storage::findPartition(F("lfs1")) ? F("true") : F("false"));
	if(!Storage::findPartition(PART0) && !Storage::findPartition(F("lfs1"))) {
		// mount existing data partition
		cdebug_i(APPLICATION, "Application::init: " ANSI_COLOR_BLUE "application init (with spiffs) => Mounting file system" ANSI_COLOR_RESET);

		cdebug_i(APPLICATION, "Application::init: " ANSI_COLOR_BLUE "application init => switching file systems - partition 1" ANSI_COLOR_RESET);
		ota.switchPartitions();
		cdebug_i(APPLICATION, "Application::init: " ANSI_COLOR_BLUE "application init => saving config" ANSI_COLOR_RESET);
	}

#endif

	//initialize timers
	_uptimetimer.initializeMs(1000, TimerDelegate(&Application::uptimeCounter, this)).start();
	_checkRamTimer.initializeMs(10000, TimerDelegate(&Application::checkRam, this)).start();
	_sendTelemetryTimer.initializeMs(60000, TimerDelegate(&Application::sendTelemetry, this)).start();
	EVENT_QUEUE_MONITOR_START();
	CALLBACK_TIMING_START();

	// Once we've stayed up this long without crashing, declare the running ROM
	// healthy and clear the crash-loop counters (enforces the "within x seconds" window).
	_crashHealthyTimer.initializeMs(CRASHLOOP_HEALTHY_MS, TimerDelegate(&Application::markFirmwareHealthy, this)).startOnce();

#ifdef ARCH_ESP8266
	// load boot information
	uint8 bootmode, bootslot;
	cdebug_i(APPLICATION, "Application::init: " ANSI_COLOR_BLUE "loading boot info" ANSI_COLOR_RESET);
	if(rboot_get_last_boot_mode(&bootmode)) {
		if(bootmode == MODE_TEMP_ROM) {
			cdebug_i(APPLICATION, "Application::init: " ANSI_COLOR_BLUE "temp boot, rebooting after OTA" ANSI_COLOR_RESET);
			System.restart();
		} else {
			cdebug_i(APPLICATION, "Application::init: " ANSI_COLOR_BLUE "normal boot" ANSI_COLOR_RESET);
		}
		_bootmode = bootmode;
	}
#endif

cdebug_i(APPLICATION, "Application::init: " ANSI_COLOR_BLUE "check running partition" ANSI_COLOR_RESET);
// TODO(ota-integration): avoid reaching into ota internals (app.ota.ota).
// Use only ApplicationOTA wrapper methods to keep module boundaries stable.
auto part=app.ota.ota.getRunningPartition();
cdebug_i(APPLICATION, "Application::init: " ANSI_COLOR_BLUE "running partition " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, part.name());

#if defined(ARCH_ESP8266) || defined(ARCH_ESP32) || defined(ARCH_HOST)
	// Mount the data filesystem on every architecture. On Host this drives the
	// emulated flash backing file + LittleFS (the same code path as the device),
	// instead of the host-OS passthrough which bypassed LittleFS and the OTA
	// staging logic entirely.
	mountfs(getRomSlot());
	// ToDo - rework mounting filesystem
	if(_fs_mounted) {
		Directory dir;
		if(dir.open()) {
			while(dir.next()) {
				Serial.print(_F("  "));
				Serial.println(dir.stat().name);
			}
		}
		Serial << dir.count() << _F(" files found") << endl << endl;
	}
#endif

	// TODO(ota-integration): checkAtBoot() is also called later in init().
	// Consolidate to a single invocation point and document ordering constraints.
#if defined(ARCH_ESP8266) || defined(ARCH_ESP32)
	app.ota.checkAtBoot();
#endif
	(void)getFreeHeapSize(); // sample heap after fs mount + OTA check

	// initialize config and data
	// Snapshot the stores before any file-level migration or ConfigDB load, so
	// the pre-migration state is always recoverable from lfs1. The snapshot is
	// only committed once the firmware has proven stable (markFirmwareHealthy).
	configBackup.beginBoot();
	migrateWebappStore();
	if(!migrateLegacyHaMqttConfig()) {
		cdebug_e(APPLICATION, "Application::init: " ANSI_COLOR_RED "legacy HA config migration failed; network store parked for retry, defaults in effect this boot" ANSI_COLOR_RESET);
	}
	cfg =  std::make_unique<AppConfig>(configDB_PATH);
	data = std::make_unique<AppData>(dataDB_PATH);
	socPins = std::make_unique<Pins>(pinsDB_PATH);
#if HAS_AS7341_EXTENSION
	as7341 = std::make_unique<As7341Extension>();
#endif
#if HAS_INA219_EXTENSION
	ina219 = std::make_unique<Ina219Extension>();
	ina219->setUpdateHandler([this]() { webserver.publishIna219(); });
#endif
	api = std::make_unique<Api>();
	controllers = std::make_unique<Controllers>();
	(void)getFreeHeapSize(); // sample heap after ConfigDB + Controllers construction

	{
		Pins::Root pins(*socPins);
		FSTR::Stream versionStream(soc_pins_defaults);
		const uint32_t defaultsVersion = getVersion(versionStream);
		const uint32_t currentVersion = pins.getVersion();
		if(defaultsVersion != uint32_t(-1) && defaultsVersion > currentVersion) {
			if(auto pinsUpdate = pins.update()) {
				cdebug_i(APPLICATION, "Importing SoC pin capability revision %u (stored %u)", defaultsVersion,
						 currentVersion);
				FSTR::Stream defaultsStream(soc_pins_defaults);
				const auto status = pinsUpdate.importFromStream(ConfigDB::Json::format, defaultsStream);
				if(!status) {
					cdebug_e(APPLICATION, "SoC pin capability import failed: %s", status.toString().c_str());
				}
			}
		}
	}
	{
		AppConfig::Hardware hardware(*cfg);
		if(hardware.availablePins.getItemCount() || hardware.boards.getItemCount() || hardware.templates.getItemCount()) {
			if(auto hardwareUpdate = hardware.update()) {
				hardwareUpdate.availablePins.clear();
				hardwareUpdate.boards.clear();
				hardwareUpdate.templates.clear();
				hardwareUpdate.setVersion(0);
			}
		}
	}
	if(!seedHardwareCatalog()) {
		cdebug_w(APPLICATION, "Could not seed the hardware catalog working copy");
	}
	{
		String error;
		if(!configureHardwareInputs(error)) {
			cdebug_e(APPLICATION, "Startup input configuration rejected: %s", error.c_str());
		}
#ifndef ARCH_HOST
		if(_clearPin >= 0 && digitalRead(_clearPin) == (_clearActiveLow ? LOW : HIGH)) {
			cdebug_i(APPLICATION, "Clear input held at boot; forgetting WiFi settings");
			network.forgetWifi();
		}
#endif
	}

	cdebug_i(APPLICATION, "Application::init: " ANSI_COLOR_BLUE "hardware config loaded" ANSI_COLOR_RESET);


// check if we need to reset settings


	// check ota
#ifdef ARCH_ESP8266
	// TODO(ota-integration): duplicate boot-state check; review with the earlier
	// checkAtBoot() call and keep exactly one call site unless two-phase behavior
	// is explicitly required and documented.
	ota.checkAtBoot();
#endif

	{
		cdebug_i(APPLICATION, "Application::init: " ANSI_COLOR_BLUE "application init => checking ConfigDB" ANSI_COLOR_RESET);
		AppConfig::General general(*cfg);
		cdebug_i(APPLICATION, "Application::init: " ANSI_COLOR_BLUE "application init => config is " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, general.getIsInitialized()?"initialized":"not initialized");
		if(!general.getIsInitialized()) {
			cdebug_i(APPLICATION, "Application::init: " ANSI_COLOR_BLUE "application init => reading config" ANSI_COLOR_RESET);

			cdebug_i(APPLICATION, "Application::init: " ANSI_COLOR_BLUE "first run" ANSI_COLOR_RESET);
			_first_run = true;

			if(auto generalUpdate = general.update()) {
				generalUpdate.setIsInitialized(true);
			}

		} else {
			cdebug_i(APPLICATION, "Application::init: " ANSI_COLOR_BLUE "ConfigDB already initialized. retaining active hardware configuration" ANSI_COLOR_RESET);
			{
			if (auto generalUpdate= general.update()){
				generalUpdate.supportedColorModels.loadArrayDefaults();
				}
			}
		}
	}

	// prepare active hosts list
	{
		// pre-allocate heap for the visible hosts vector.
		// this should adapt to the number of hosts detected in earlier boots
			   AppData::Controllers controllers(*app.data);

		auto myId=(uint32_t)system_get_chip_id();
		AppConfig::General general(*cfg);
		String myName=general.getDeviceName();
		if(myName.length()<=0){
			char myName_buf[64];
			snprintf(myName_buf, sizeof(myName_buf), "rgbww-%x", myId);
			myName = myName_buf;
		}
		app.controllers->addOrUpdate( myId,myName, WifiStation.getIP().toString(), 1200, Controllers::HostType::HOST_TYPE_CONTROLLER); // add myself to the list
	}



	/// initialize led ctrl
	rgbwwctrl.init();
	cdebug_i(APPLICATION, "Application::init: " ANSI_COLOR_BLUE "ledctrl initialized" ANSI_COLOR_RESET);
	(void)getFreeHeapSize(); // sample heap after LED ctrl init (PWM + color config)

	initButtons();
	cdebug_i(APPLICATION, "Application::init: " ANSI_COLOR_BLUE "buttons initialized" ANSI_COLOR_RESET);

	// initialize webserver
	app.webserver.init();
	cdebug_i(APPLICATION, "Application::init: " ANSI_COLOR_BLUE "webserver initialized" ANSI_COLOR_RESET);
	(void)getFreeHeapSize(); // sample heap after route registration

	cdebug_i(APPLICATION, "Application::init: " ANSI_COLOR_BLUE "pin config string " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, fileMap["pin_config"]);

	cdebug_i(APPLICATION, "Application::init: " ANSI_COLOR_BLUE "start network init" ANSI_COLOR_RESET);
	// initialize networking
	network.init();
#if STATUS_DISPLAY
	statusDisplay = StatusDisplay::createIfConnected(STATUS_DISPLAY_SDA, STATUS_DISPLAY_SCL, STATUS_DISPLAY_ADDRESS);
	if(statusDisplay) {
		auto refreshDisplay = [this]() {
				if(network.isApActive()) {
					statusDisplay->refreshAccessPoint(WifiAccessPoint.getIP().toString(),
						WifiAccessPoint.getSSID(), WifiAccessPoint.getPassword());
					return;
				}
			AppConfig::General general(*cfg);
			String name = general.getDeviceName();
			if(name.length() == 0) {
				name = F("rgbww-") + String(system_get_chip_id(), HEX);
			}
			String address = F("Not connected");
			if(WifiStation.isConnected()) {
				address = WifiStation.getIP().toString();
			}
			statusDisplay->refresh(name, address);
		};
		refreshDisplay();
		statusDisplayTimer.initializeMs(1000, refreshDisplay).start();
	}
#endif
#if HAS_AS7341_EXTENSION
	if(as7341) {
		as7341->configureBus(_hardwareInputs.i2cEnabled);
	}
#endif
#if HAS_INA219_EXTENSION
	if(ina219) ina219->configureBus(_hardwareInputs.i2cEnabled);
#endif
	cdebug_i(APPLICATION, "Application::init: " ANSI_COLOR_BLUE "network initizalized, ssid: " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, WifiStation.getSSID().c_str());
	(void)getFreeHeapSize(); // sample heap after WiFi init
	{
		AppConfig::Network network(*cfg);
		if(network.rsyslog.getEnabled()) {
			String host = network.rsyslog.getHost();
			uint16_t port = network.rsyslog.getPort();
			AppConfig::General general(*cfg);
			String myName=general.getDeviceName();
			cdebug_i(APPLICATION, "Application::init: " ANSI_COLOR_BLUE "Initializing remote syslog with host " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE " and port " ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, host.c_str(), port);
#if !(defined SMING_RELEASE) && (defined RSYSLOG)
			app.udpSyslogStream.begin(host, port, myName, F("Lightinator"));
#endif
		} else {
			cdebug_i(APPLICATION, "Application::init: " ANSI_COLOR_BLUE "Remote syslog disabled" ANSI_COLOR_RESET);
		}
	}


}
void Application::initButtons()
{
	String error;
	if(!configureHardwareInputs(error)) {
		cdebug_e(APPLICATION, "Hardware input configuration rejected: %s", error.c_str());
	}
}

String Application::inputsSignature() const
{
	AppConfig::Hardware hardware(*cfg);
	MemoryDataStream stream;
	hardware.configuration.system.exportToStream(ConfigDB::Json::format, stream);
	hardware.configuration.buttons.exportToStream(ConfigDB::Json::format, stream);
	hardware.configuration.buses.exportToStream(ConfigDB::Json::format, stream);
	hardware.configuration.boardProfile.exportToStream(ConfigDB::Json::format, stream);
	return stream.readString(stream.available());
}

bool Application::validateHardwareInputs(const HardwareInputs& inputs, String& error) const
{
#if HAS_AS7341_EXTENSION
	if(as7341 && as7341->busy() &&
	   (inputs.i2cEnabled != _hardwareInputs.i2cEnabled || inputs.sda != _hardwareInputs.sda ||
	    inputs.scl != _hardwareInputs.scl || inputs.frequency != _hardwareInputs.frequency)) {
		error = F("Cannot reconfigure I2C while AS7341 measurement is active");
		return false;
	}
#endif
#if STATUS_DISPLAY
	if(statusDisplay && _hardwareInputs.i2cEnabled && !inputs.i2cEnabled) {
		error = F("Cannot disable I2C while the status display is active");
		return false;
	}
#else
	(void)inputs;
	(void)error;
#endif
	return true;
}

bool Application::configureHardwareInputs(String& error)
{
	const String signature = inputsSignature();
	if(signature == _inputsSignature) {
		return true;
	}
	HardwareInputs next;
	if(!rgbwwctrl.resolveInputs(next, error) || !validateHardwareInputs(next, error)) {
		return false;
	}
	const bool busChanged = next.i2cEnabled != _hardwareInputs.i2cEnabled || next.sda != _hardwareInputs.sda ||
		next.scl != _hardwareInputs.scl || next.frequency != _hardwareInputs.frequency;
	std::vector<InputState> states(next.buttons.size());
	_buttonPollTimer.stop();
	_resetPinTimer.stop();
	for(const auto& button : _hardwareInputs.buttons) {
		pinMode(button.gpio, INPUT);
	}
	if(_clearPin >= 0) {
		pinMode(_clearPin, INPUT);
	}
	if(busChanged) {
#if STATUS_DISPLAY
		if(!statusDisplay) {
#endif
			if(_hardwareInputs.i2cEnabled) {
				Wire.end();
			}
			if(next.i2cEnabled) {
				Wire.begin(next.sda, next.scl);
				Wire.setClock(next.frequency);
			}
#if STATUS_DISPLAY
		}
#endif
	}
	auto applyPin = [](const ConfiguredInput& input) {
		pinMode(input.gpio, input.internalPullUp ? INPUT_PULLUP : INPUT);
#ifdef ARCH_ESP32
		if(input.internalPullDown) {
			gpio_set_pull_mode((gpio_num_t)input.gpio, GPIO_PULLDOWN_ONLY);
		}
#endif
	};
	for(unsigned index = 0; index < next.buttons.size(); ++index) {
		const auto& button = next.buttons[index];
		applyPin(button);
		states[index].sample = states[index].pressed = digitalRead(button.gpio) == (button.activeLow ? LOW : HIGH);
		states[index].changedAt = millis();
		cdebug_i(APPLICATION, "Button %s: GPIO%d, active %s, debounce %u ms, internal pulls %u/%u", button.id.c_str(),
			button.gpio, button.activeLow ? "low" : "high", unsigned(button.debounceMs), unsigned(button.internalPullUp),
			unsigned(button.internalPullDown));
	}
	_clearPin = next.clear.gpio;
	_clearActiveLow = next.clear.activeLow;
	_clearHoldCounter = 0;
	if(_clearPin >= 0) {
		applyPin(next.clear);
#ifndef ARCH_HOST
		_resetPinTimer.initializeMs(100, TimerDelegate(&Application::pollResetButton, this)).start();
#endif
	}
	_hardwareInputs = std::move(next);
#if HAS_AS7341_EXTENSION
	if(busChanged && as7341) {
		as7341->configureBus(_hardwareInputs.i2cEnabled);
	}
#endif
#if HAS_INA219_EXTENSION
	if(busChanged && ina219) ina219->configureBus(_hardwareInputs.i2cEnabled);
#endif
	_buttonStates.swap(states);
	if(!_hardwareInputs.buttons.empty()) {
		_buttonPollTimer.initializeMs(10, TimerDelegate(&Application::pollButtons, this)).start();
	}
	_inputsSignature = signature;
	cdebug_i(APPLICATION, "Hardware inputs applied: %u buttons, clear GPIO%d, I2C %s SDA%d SCL%d %u Hz",
		unsigned(_hardwareInputs.buttons.size()), _clearPin, _hardwareInputs.i2cEnabled ? "enabled" : "disabled",
		_hardwareInputs.sda, _hardwareInputs.scl, unsigned(_hardwareInputs.frequency));
	return true;
}

std::unique_ptr<FSTR::Stream> Application::hardwareCatalogSeedStream() const
{
	return std::make_unique<FSTR::Stream>(hardware_catalog);
}

RGBWWLed* Application::getLight(int32_t index, String& error) const
{
	for(const auto& light : lights) {
		if(index >= 0 ? light.index == uint16_t(index) : light.isDefault) {
			return light.led.get();
		}
	}
	AppConfig::Hardware hardware(*cfg);
	for(auto configured : hardware.configuration.lights) {
		if(index >= 0 ? configured.getIndex() == uint16_t(index) : configured.getIsDefault()) {
			error = index >= 0 ? F("Configured light is not initialized") : F("Configured default light is not initialized");
			return nullptr;
		}
	}
	error = index >= 0 ? F("Configured light index not found") : F("No default light is configured");
	return nullptr;
}

void Application::pollButtons()
{
	CALLBACK_TIMING_SCOPE(timing, Buttons);
	const uint32_t now = millis();
	for(unsigned index = 0; index < _hardwareInputs.buttons.size(); ++index) {
		const auto& button = _hardwareInputs.buttons[index];
		auto& state = _buttonStates[index];
		const bool pressed = digitalRead(button.gpio) == (button.activeLow ? LOW : HIGH);
		if(pressed != state.sample) {
			state.sample = pressed;
			state.changedAt = now;
		}
		if(state.pressed != state.sample && uint32_t(now - state.changedAt) >= button.debounceMs) {
			state.pressed = state.sample;
			cdebug_i(APPLICATION, "Button %s: %s", button.id.c_str(), state.pressed ? "pressed" : "released");
			if(state.pressed) {
				onButtonTogglePressed(button.gpio);
			}
		}
	}
}

// Will be called when system initialization was completed
void Application::startServices()
{
	cdebug_i(APPLICATION, "Application::startServices: " ANSI_COLOR_BLUE "Application::startServices" ANSI_COLOR_RESET);

	rgbwwctrl.start();
	static Timer webserverStartTimer;
    webserverStartTimer.initializeMs(4000, TimerDelegate([this]() {
        cdebug_i(APPLICATION, "Application::startServices: " ANSI_COLOR_BLUE "starting webserver after delay" ANSI_COLOR_RESET);
        webserver.start();

        {
            cdebug_i(APPLICATION, "Application::startServices: " ANSI_COLOR_BLUE "starting NTP" ANSI_COLOR_RESET);
            AppConfig::Root appcfg(*cfg);
            if(appcfg.events.getServerEnabled()) {
                eventserver.setEnabled(true);
                eventserver.start(app.webserver);
            }
        } // end of ConfigDB root context
    })).startOnce();
	{
		cdebug_i(APPLICATION, "Application::startServices: " ANSI_COLOR_BLUE "starting NTP" ANSI_COLOR_RESET);
		AppConfig::Root appcfg(*cfg);
		if(appcfg.events.getServerEnabled()) {
			eventserver.setEnabled(true);
			eventserver.start(app.webserver);
		}
	} // end of ConfigDB root context
}
void Application::startNetworkServices()
{
	cdebug_i(APPLICATION, "Application::startNetworkServices: " ANSI_COLOR_BLUE "starting mqtt" ANSI_COLOR_RESET);
	bool mqttEnabled = false;
	{
		AppConfig::Network network(*cfg);
		AppConfig::General general(*cfg);
		cdebug_i(APPLICATION, "Application::startNetworkServices: " ANSI_COLOR_BLUE "mqtt enabled: " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, network.mqtt.getEnabled() ? "true" : "false");
		String mqttClientId;
		if(general.getDeviceName().length() > 0) {
			mqttClientId = general.getDeviceName();
		} else {
			mqttClientId = F("rgbww_") + String(WifiStation.getMAC());
		}
		cdebug_i(APPLICATION, "Application::startNetworkServices: " ANSI_COLOR_BLUE "mqtt client id: " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, mqttClientId.c_str());
		mqttEnabled = network.mqtt.getEnabled();
	} // close ConfigDB contexts before mqttclient.init() opens its own
	mqttclient.init(); // initialize mqtt client with node name
	cdebug_i(APPLICATION, "Application::startNetworkServices: " ANSI_COLOR_BLUE "mqtt client initialized" ANSI_COLOR_RESET);
	(void)getFreeHeapSize(); // sample heap after MQTT client init
	if(mqttEnabled) {
		mqttclient.start();
	}
	telemetryClient.start();

}

void Application::stopServices()
{
	cdebug_i(APPLICATION, "Application::stopServices: " ANSI_COLOR_BLUE "Application::stopServices" ANSI_COLOR_RESET);

	// Stop timers first so no new work is queued while sockets are closing.
	_systimer.stop();
	_uptimetimer.stop();
	_checkRamTimer.stop();
	_resetPinTimer.stop();

#if defined(ARCH_HOST) && !defined(SMING_RELEASE) && defined(RSYSLOG)
	m_setPuts(nullptr);
	udpSyslogStream.end();
	debugStream.end();
#endif

	rgbwwctrl.stop();
	eventserver.stop();
	webserver.stop();
	mqttclient.stop();
	telemetryClient.stop();

	if(network.isApActive()) {
		network.stopAp();
	}
}

void Application::logRestart(){
	char msg[128];
	m_snprintf(msg, sizeof(msg), "restart, reason: %u, exccause: %u",
	           (unsigned int)app.rtc_info->reason, (unsigned int)app.rtc_info->exccause);
	telemetryClient.log(msg);
}

#ifdef ARCH_ESP8266
void Application::readCrashDump()
{
	CrashDump dump{};
	system_rtc_mem_read(CRASH_RTC_SLOT, &dump, sizeof(dump));
	if(dump.magic == CRASH_RTC_MAGIC || dump.magic == CRASH_RTC_MAGIC_OVERFLOW) {
		g_crashDump = dump;
		g_crashDumpValid = true;
		g_crashTelemetryPending = true;

		// Clear magic so it doesn't re-report on subsequent reboots
		dump.magic = 0;
		system_rtc_mem_write(CRASH_RTC_SLOT, &dump, sizeof(dump));
	}
}
#elif defined(ARCH_ESP32)
#if CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH && CONFIG_ESP_COREDUMP_DATA_FORMAT_ELF
static char g_crashTask[sizeof(esp_core_dump_summary_t::exc_task) + 1];
static char g_crashPanicReason[128];
static uint32_t g_coreDumpPartSize;
static uint32_t g_coreDumpImageSize;

// Raw stack memory of the crashed task (from SP upwards), reported as an IDF-style
// "Stack memory:" block. Larger than CrashDump::stackWords, which feeds telemetry.
static constexpr uint32_t CRASH_ESP32_STACK_WORDS = 256;
static uint32_t g_crashStack[CRASH_ESP32_STACK_WORDS];
static uint32_t g_crashStackBase;
static uint32_t g_crashStackCount;

#if CONFIG_IDF_TARGET_ARCH_XTENSA
// Leading part of XtExcFrame (xtensa_context.h): the crashed task's stack segment
// in the core dump starts with the exception frame saved by the panic handler.
struct XtExcFrameHead {
	uint32_t exit, pc, ps;
	uint32_t a[16];
	uint32_t sar, exccause, excvaddr;
	uint32_t lbeg, lend, lcount;
};
static XtExcFrameHead g_crashFrame;
static bool g_crashFrameValid;
static uint32_t g_crashBacktrace[sizeof(esp_core_dump_bt_info_t::bt) / sizeof(uint32_t)];
static uint32_t g_crashBacktraceDepth;
static bool g_crashBacktraceCorrupted;

struct CoreDumpElfHdr {
	uint8_t ident[16];
	uint16_t type, machine;
	uint32_t version, entry, phoff, shoff, flags;
	uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};
struct CoreDumpElfPhdr {
	uint32_t type, offset, vaddr, paddr, filesz, memsz, flags, align;
};
static constexpr uint32_t COREDUMP_PT_LOAD = 1;
// core_dump_header_t (data_len, version, tasks_num, tcb_sz, mem_segs_num, chip_rev) precedes the ELF image
static constexpr uint32_t COREDUMP_HEADER_SIZE = 6 * sizeof(uint32_t);

// The summary only carries backtrace PCs on Xtensa, so pull the exception frame and
// raw stack of the crashed task straight out of the ELF image. Like IDF's own summary
// parser, this assumes the task's stack segment directly follows its TCB segment.
static void readCoreDumpTaskStack(const esp_partition_t* part, uint32_t imageSize, uint32_t tcb)
{
	const void* map = nullptr;
	esp_partition_mmap_handle_t handle;
	if(esp_partition_mmap(part, 0, imageSize, ESP_PARTITION_MMAP_DATA, &map, &handle) != ESP_OK) {
		return;
	}
	auto image = static_cast<const uint8_t*>(map);
	auto elf = image + COREDUMP_HEADER_SIZE;
	const uint32_t elfSize = imageSize - COREDUMP_HEADER_SIZE;
	CoreDumpElfHdr eh;
	memcpy(&eh, elf, sizeof(eh));
	if(memcmp(eh.ident, "\x7f" "ELF", 4) != 0 || eh.phentsize != sizeof(CoreDumpElfPhdr) ||
	   eh.phoff + uint32_t(eh.phnum) * sizeof(CoreDumpElfPhdr) > elfSize) {
		esp_partition_munmap(handle);
		return;
	}
	bool tcbFound = false;
	for(unsigned i = 0; i < eh.phnum; ++i) {
		CoreDumpElfPhdr ph;
		memcpy(&ph, elf + eh.phoff + i * sizeof(ph), sizeof(ph));
		if(ph.type != COREDUMP_PT_LOAD) {
			continue;
		}
		if(!tcbFound) {
			tcbFound = (ph.vaddr == tcb);
			continue;
		}
		if(ph.offset + ph.filesz > elfSize || ph.filesz < sizeof(XtExcFrameHead)) {
			break;
		}
		memcpy(&g_crashFrame, elf + ph.offset, sizeof(g_crashFrame));
		if(g_crashFrame.pc & 0x80000000u) {
			// Windowed-ABI return address encoding (see esp_cpu_process_stack_pc)
			g_crashFrame.pc = (g_crashFrame.pc & 0x3fffffffu) | 0x40000000u;
		}
		g_crashFrameValid = true;

		const uint32_t sp = g_crashFrame.a[1];
		const uint32_t segEnd = ph.vaddr + ph.filesz;
		const uint32_t from = (sp >= ph.vaddr && sp < segEnd) ? (sp & ~3u) : ph.vaddr;
		const uint32_t words = std::min<uint32_t>((segEnd - from) / sizeof(uint32_t), CRASH_ESP32_STACK_WORDS);
		memcpy(g_crashStack, elf + ph.offset + (from - ph.vaddr), words * sizeof(uint32_t));
		g_crashStackBase = from;
		g_crashStackCount = words;
		break;
	}
	esp_partition_munmap(handle);
}
#endif // CONFIG_IDF_TARGET_ARCH_XTENSA
#endif

void Application::readCrashDump()
{
#if CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH && CONFIG_ESP_COREDUMP_DATA_FORMAT_ELF
	const esp_partition_t* part =
		esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_COREDUMP, nullptr);
	if(part == nullptr) {
		cdebug_e(APPLICATION, "Application::readCrashDump: " ANSI_COLOR_RED "no coredump partition, crashes cannot be captured" ANSI_COLOR_RESET);
		return;
	}
	g_coreDumpPartSize = part->size;

	uint32_t imageSize = 0;
	if(esp_partition_read(part, 0, &imageSize, sizeof(imageSize)) != ESP_OK || imageSize == 0xFFFFFFFFu) {
		// Blank (erased) partition: no crash since the last report.
		return;
	}
	esp_err_t err = esp_core_dump_image_check();
	if(err != ESP_OK) {
		cdebug_e(APPLICATION, "Application::readCrashDump: " ANSI_COLOR_RED "core dump present but unusable (" ANSI_COLOR_CYAN "%s" ANSI_COLOR_RED ", " ANSI_COLOR_CYAN "%u" ANSI_COLOR_RED "/" ANSI_COLOR_CYAN "%u" ANSI_COLOR_RED " bytes), erasing" ANSI_COLOR_RESET,
				 esp_err_to_name(err), imageSize, g_coreDumpPartSize);
		esp_core_dump_image_erase();
		return;
	}
	g_coreDumpImageSize = imageSize;

	// Large on RISC-V (embedded stack dump), so keep it off the stack.
	auto summary = static_cast<esp_core_dump_summary_t*>(malloc(sizeof(esp_core_dump_summary_t)));
	if(summary == nullptr) {
		cdebug_e(APPLICATION, "Application::readCrashDump: " ANSI_COLOR_RED "no memory for core dump summary, keeping image for next boot" ANSI_COLOR_RESET);
		return;
	}

	err = esp_core_dump_get_summary(summary);
	if(err == ESP_OK) {
		CrashDump dump{};
		dump.magic = CRASH_COREDUMP_MAGIC;
		dump.reason = (rtc_info != nullptr) ? rtc_info->reason : 0;
		dump.epc1 = summary->exc_pc;
#if CONFIG_IDF_TARGET_ARCH_XTENSA
		// Xtensa: the summary carries a decoded backtrace rather than raw stack,
		// so stackWords holds backtrace PCs (decode-stacktrace.py handles either).
		const auto& ex = summary->ex_info;
		dump.exccause = ex.exc_cause;
		dump.excvaddr = ex.exc_vaddr;
		dump.epc2 = (ex.epcx_reg_bits & (1 << 1)) ? ex.epcx[1] : 0;
		dump.epc3 = (ex.epcx_reg_bits & (1 << 2)) ? ex.epcx[2] : 0;
		dump.stackBase = ex.exc_a[1];
		const uint32_t depth = std::min<uint32_t>(summary->exc_bt_info.depth, CRASH_STACK_WORDS);
		memcpy(dump.stackWords, summary->exc_bt_info.bt, depth * sizeof(uint32_t));
		dump.stackCount = depth;

		g_crashBacktraceDepth = std::min<uint32_t>(summary->exc_bt_info.depth, sizeof(g_crashBacktrace) / sizeof(g_crashBacktrace[0]));
		memcpy(g_crashBacktrace, summary->exc_bt_info.bt, g_crashBacktraceDepth * sizeof(uint32_t));
		g_crashBacktraceCorrupted = summary->exc_bt_info.corrupted;

		readCoreDumpTaskStack(part, imageSize, summary->exc_tcb);
		if(g_crashFrameValid && dump.exccause == 0 && dump.excvaddr == 0) {
			// The extra-info note can lack EXCCAUSE/EXCVADDR; the saved frame always has them.
			dump.exccause = g_crashFrame.exccause;
			dump.excvaddr = g_crashFrame.excvaddr;
		}
#else
		// RISC-V: no on-device backtrace; keep the raw stack words starting at SP.
		const auto& ex = summary->ex_info;
		dump.exccause = ex.mcause;
		dump.excvaddr = ex.mtval;
		dump.depc = ex.ra;
		dump.stackBase = ex.sp;
		const uint32_t words = std::min<uint32_t>(summary->exc_bt_info.dump_size / sizeof(uint32_t), CRASH_STACK_WORDS);
		memcpy(dump.stackWords, summary->exc_bt_info.stackdump, words * sizeof(uint32_t));
		dump.stackCount = words;

		g_crashStackBase = ex.sp;
		g_crashStackCount = std::min<uint32_t>(summary->exc_bt_info.dump_size / sizeof(uint32_t), CRASH_ESP32_STACK_WORDS);
		memcpy(g_crashStack, summary->exc_bt_info.stackdump, g_crashStackCount * sizeof(uint32_t));
#endif
		g_crashDump = dump;
		g_crashDumpValid = true;
		g_crashTelemetryPending = true;

		memcpy(g_crashTask, summary->exc_task, sizeof(summary->exc_task));
		g_crashTask[sizeof(g_crashTask) - 1] = '\0';
		if(esp_core_dump_get_panic_reason(g_crashPanicReason, sizeof(g_crashPanicReason)) != ESP_OK) {
			g_crashPanicReason[0] = '\0';
		}
	} else {
		cdebug_e(APPLICATION, "Application::readCrashDump: " ANSI_COLOR_RED "failed to read core dump summary (" ANSI_COLOR_CYAN "%s" ANSI_COLOR_RED ")" ANSI_COLOR_RESET,
				 esp_err_to_name(err));
	}
	free(summary);

	// Erase so it doesn't re-report on subsequent reboots
	esp_core_dump_image_erase();
#endif
}
#endif

void Application::checkCrashLoop()
{
	CrashLoopGuard g = loadCrashGuard();
	bool reseeded = false;
	if(g.magic != CRASHLOOP_MAGIC) {
		// Uninitialised RTC (power-on / brown-out / first boot): start clean.
		g.magic = CRASHLOOP_MAGIC;
		g.bootCount = 0;
		g.switchCount = 0;
		reseeded = true;
	}

	const uint32_t reason = (rtc_info != nullptr) ? rtc_info->reason : uint32_t(REASON_DEFAULT_RST);

	// Reset-reason codes are unreliable on the ESP8266: many hard faults (heap
	// corruption, hangs, brown-outs) surface as a bare watchdog/unknown reset that
	// is NOT reported as an exception. So instead of whitelisting "crash" reasons we
	// count *every* boot that wasn't a deliberate restart, and clear the counter
	// once the firmware has proven it can stay up (markFirmwareHealthy). Only an
	// intentional software restart (config apply, OTA, our own ROM switch) and
	// wake-from-deep-sleep are treated as healthy reboots.
	const bool deliberate = (reason == REASON_SOFT_RESTART) || (reason == REASON_DEEP_SLEEP_AWAKE);

	cdebug_i(APPLICATION, "Application::checkCrashLoop: " ANSI_COLOR_BLUE "crash-loop guard: boot reason=" ANSI_COLOR_CYAN "%u" ANSI_COLOR_BLUE " deliberate=" ANSI_COLOR_CYAN "%u" ANSI_COLOR_BLUE " loaded count=" ANSI_COLOR_CYAN "%u" ANSI_COLOR_BLUE "/" ANSI_COLOR_CYAN "%u" ANSI_COLOR_BLUE " switches=" ANSI_COLOR_CYAN "%u" ANSI_COLOR_BLUE " magic=" ANSI_COLOR_CYAN "%s" ANSI_COLOR_RESET,
			reason, (unsigned)deliberate, g.bootCount, (unsigned)CRASHLOOP_THRESHOLD, g.switchCount, reseeded ? "reseeded" : "ok");

	if(deliberate) {
		// Intentional reboot: don't hold it against the firmware. The healthy timer
		// clears the counter once we've stayed up long enough. Persist in case we
		// freshly seeded the magic.
		saveCrashGuard(g);
		return;
	}

	if(g.bootCount < 0xFFFF) {
		g.bootCount++;
	}
	cdebug_w(APPLICATION, "Application::checkCrashLoop: " ANSI_COLOR_YELLOW "crash-loop guard: unexpected reboot (reason " ANSI_COLOR_CYAN "%u" ANSI_COLOR_YELLOW ") count=" ANSI_COLOR_CYAN "%u" ANSI_COLOR_YELLOW "/" ANSI_COLOR_CYAN "%u" ANSI_COLOR_YELLOW " switches=" ANSI_COLOR_CYAN "%u" ANSI_COLOR_RESET,
			reason, g.bootCount, (unsigned)CRASHLOOP_THRESHOLD, g.switchCount);

	if(g.bootCount < CRASHLOOP_THRESHOLD) {
		saveCrashGuard(g);
		return;
	}

	if(g.switchCount >= CRASHLOOP_MAX_SWITCHES) {
		// Both ROMs already tried and still crashing — stop flipping to avoid an
		// endless ping-pong (and needless flash writes). Keep switchCount so we
		// remember, but clear crashCount so we don't re-evaluate every single boot.
		cdebug_e(APPLICATION, "Application::checkCrashLoop: " ANSI_COLOR_RED "crash-loop guard: switch budget (" ANSI_COLOR_CYAN "%u" ANSI_COLOR_RED ") exhausted; both ROMs appear unstable. Staying put until power-cycle / re-flash / OTA." ANSI_COLOR_RESET,
				(unsigned)CRASHLOOP_MAX_SWITCHES);
		g.bootCount = 0;
		saveCrashGuard(g);
		return;
	}

#if defined(ARCH_ESP8266) || defined(ARCH_ESP32)
	g.switchCount++;
	g.bootCount = 0;
	saveCrashGuard(g); // persist BEFORE restart so the decision survives the reboot
	auto before = ota.ota.getRunningPartition();
	auto after = ota.ota.getNextBootPartition();
	cdebug_e(APPLICATION, "Application::checkCrashLoop: " ANSI_COLOR_RED "crash-loop guard: " ANSI_COLOR_CYAN "%u" ANSI_COLOR_RED " crashes in a row -> switching ROM from " ANSI_COLOR_CYAN "%s" ANSI_COLOR_RED " to " ANSI_COLOR_CYAN "%s" ANSI_COLOR_RED " (switch #" ANSI_COLOR_CYAN "%u" ANSI_COLOR_RED ")" ANSI_COLOR_RESET,
			(unsigned)CRASHLOOP_THRESHOLD, before.name().c_str(), after.name().c_str(), g.switchCount);
	if(ota.ota.setBootPartition(after)) {
		System.restart(100);
		return;
	}
	// Switch failed: undo the accounting so we can retry next crash.
	cdebug_e(APPLICATION, "Application::checkCrashLoop: " ANSI_COLOR_RED "crash-loop guard: setBootPartition failed, staying on current ROM" ANSI_COLOR_RESET);
	g.switchCount--;
	saveCrashGuard(g);
#else
	// No OTA/ROM switching on host builds.
	g.bootCount = 0;
	saveCrashGuard(g);
#endif
}

void Application::markFirmwareHealthy()
{
	CrashLoopGuard g = loadCrashGuard();
	if(g.magic == CRASHLOOP_MAGIC && (g.bootCount != 0 || g.switchCount != 0)) {
		cdebug_i(APPLICATION, "Application::markFirmwareHealthy: " ANSI_COLOR_GREEN "crash-loop guard: firmware stable for " ANSI_COLOR_CYAN "%u" ANSI_COLOR_GREEN " ms, clearing counters (was count=" ANSI_COLOR_CYAN "%u" ANSI_COLOR_GREEN " switches=" ANSI_COLOR_CYAN "%u" ANSI_COLOR_GREEN ")" ANSI_COLOR_RESET,
				(unsigned)CRASHLOOP_HEALTHY_MS, g.bootCount, g.switchCount);
	}
	g.magic = CRASHLOOP_MAGIC;
	g.bootCount = 0;
	g.switchCount = 0;
	saveCrashGuard(g);

	// Firmware is stable: promote this boot's pre-migration snapshot into the
	// retained history (lfs1). Crashed boots never get here, so their snapshots
	// stay pending and are pruned on the next boot.
	configBackup.commitBoot();
}

void Application::reportCrashDump()
{
    // Called on every STA got-IP; only report once per boot.
    static bool reported = false;
    if(reported) {
        return;
    }
    reported = true;
    bool fullDumpReported = false;
    cdebug_i(APPLICATION, "Application::reportCrashDump: " ANSI_COLOR_BLUE "Application::reportCrashDump" ANSI_COLOR_RESET);

#ifdef ARCH_ESP8266
    if(g_crashDumpValid) {
        g_crashDumpValid = false;
        fullDumpReported = true;

        if (g_crashDump.magic == CRASH_RTC_MAGIC_OVERFLOW) {
            // Handle Stack Overflow / Corrupted SP
            cdebug_e(APPLICATION, "Application::reportCrashDump: " ANSI_COLOR_RED "*** STACK POINTER OUT OF BOUNDS ***" ANSI_COLOR_RESET);
            cdebug_e(APPLICATION, "Application::reportCrashDump: " ANSI_COLOR_RED "Corrupted SP: 0x%08x (Valid DRAM range: 0x3FFE8000 - 0x3FFFFFFF)" ANSI_COLOR_RESET,
                    g_crashDump.stackBase);

            // Format pc= line so decode-stacktrace.py still extracts the program counter
            cdebug_w(APPLICATION, "Application::reportCrashDump: " ANSI_COLOR_YELLOW "pc=0x" ANSI_COLOR_CYAN "%08x" ANSI_COLOR_YELLOW " sp=0x" ANSI_COLOR_CYAN "%08x" ANSI_COLOR_YELLOW " excvaddr=0x" ANSI_COLOR_CYAN "%08x" ANSI_COLOR_RESET,
                    g_crashDump.epc1, g_crashDump.stackBase, g_crashDump.excvaddr);

            cdebug_w(APPLICATION, "Application::reportCrashDump: " ANSI_COLOR_YELLOW "epc1=0x" ANSI_COLOR_CYAN "%08x" ANSI_COLOR_YELLOW  " epc2=0x" ANSI_COLOR_CYAN "%08x" ANSI_COLOR_YELLOW " epc3=0x" ANSI_COLOR_CYAN "%08x" ANSI_COLOR_YELLOW " exccause=" ANSI_COLOR_CYAN "%u" ANSI_COLOR_YELLOW " depc=0x" ANSI_COLOR_CYAN "%08x" ANSI_COLOR_YELLOW " reason=" ANSI_COLOR_CYAN "%u" ANSI_COLOR_RESET,
                    g_crashDump.epc1, g_crashDump.epc2, g_crashDump.epc3, g_crashDump.exccause, g_crashDump.depc, g_crashDump.reason);

            cdebug_e(APPLICATION, "Application::reportCrashDump: " ANSI_COLOR_RED "Stack dump skipped to prevent secondary execution fault." ANSI_COLOR_RESET);
        } else {
            // Standard Stack Dump Format
            cdebug_w(APPLICATION, "Application::reportCrashDump: " ANSI_COLOR_YELLOW "pc=0x" ANSI_COLOR_CYAN "%08x" ANSI_COLOR_YELLOW " sp=0x" ANSI_COLOR_CYAN "%08x" ANSI_COLOR_YELLOW " excvaddr=0x" ANSI_COLOR_CYAN "%08x" ANSI_COLOR_RESET,
                    g_crashDump.epc1, g_crashDump.stackBase, g_crashDump.excvaddr);

            cdebug_w(APPLICATION, "Application::reportCrashDump: " ANSI_COLOR_YELLOW "epc2=0x" ANSI_COLOR_CYAN "%08x" ANSI_COLOR_YELLOW " epc3=0x" ANSI_COLOR_CYAN "%08x" ANSI_COLOR_YELLOW " exccause=" ANSI_COLOR_CYAN "%u" ANSI_COLOR_YELLOW " depc=0x" ANSI_COLOR_CYAN "%08x" ANSI_COLOR_YELLOW " reason=" ANSI_COLOR_CYAN "%u" ANSI_COLOR_RESET,
                    g_crashDump.epc2, g_crashDump.epc3, g_crashDump.exccause, g_crashDump.depc, g_crashDump.reason);

            cdebug_w(APPLICATION, "Application::reportCrashDump: " ANSI_COLOR_YELLOW "Stack dump:" ANSI_COLOR_RESET);
            uint32_t addr = g_crashDump.stackBase;
            for(uint32_t i = 0; i < g_crashDump.stackCount; i += 4, addr += 16) {
                uint32_t w0 = g_crashDump.stackWords[i];
                uint32_t w1 = (i + 1 < g_crashDump.stackCount) ? g_crashDump.stackWords[i + 1] : 0;
                uint32_t w2 = (i + 2 < g_crashDump.stackCount) ? g_crashDump.stackWords[i + 2] : 0;
                uint32_t w3 = (i + 3 < g_crashDump.stackCount) ? g_crashDump.stackWords[i + 3] : 0;
                cdebug_w(APPLICATION, "Application::reportCrashDump: " ANSI_COLOR_YELLOW "" ANSI_COLOR_CYAN "%08x" ANSI_COLOR_YELLOW ":  " ANSI_COLOR_CYAN "%08x" ANSI_COLOR_YELLOW " " ANSI_COLOR_CYAN "%08x" ANSI_COLOR_YELLOW " " ANSI_COLOR_CYAN "%08x" ANSI_COLOR_YELLOW " " ANSI_COLOR_CYAN "%08x" ANSI_COLOR_RESET, addr, w0, w1, w2, w3);
            }
        }
    }
#elif defined(ARCH_ESP32) && CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH && CONFIG_ESP_COREDUMP_DATA_FORMAT_ELF
    // Emitted in ESP-IDF panic-output layout (register dump, "Backtrace:", "Stack memory:")
    // so the log server's crash collector and decode-esp32.py can parse it. No colour
    // codes inside the dump blocks to keep lines short.
    if(g_crashDumpValid) {
        g_crashDumpValid = false;
        fullDumpReported = true;

        if(g_crashPanicReason[0]) {
            cdebug_w(APPLICATION, "Application::reportCrashDump: " ANSI_COLOR_YELLOW "*** CORE DUMP FOUND *** task=" ANSI_COLOR_CYAN "%s" ANSI_COLOR_YELLOW " image=" ANSI_COLOR_CYAN "%u/%u" ANSI_COLOR_YELLOW " bytes reason=" ANSI_COLOR_CYAN "%s" ANSI_COLOR_RESET,
                    g_crashTask, g_coreDumpImageSize, g_coreDumpPartSize, g_crashPanicReason);
        } else {
            cdebug_w(APPLICATION, "Application::reportCrashDump: " ANSI_COLOR_YELLOW "*** CORE DUMP FOUND *** task=" ANSI_COLOR_CYAN "%s" ANSI_COLOR_YELLOW " image=" ANSI_COLOR_CYAN "%u/%u" ANSI_COLOR_YELLOW " bytes" ANSI_COLOR_RESET,
                    g_crashTask, g_coreDumpImageSize, g_coreDumpPartSize);
        }
        cdebug_w(APPLICATION, "Application::reportCrashDump: pc=0x%08x sp=0x%08x excvaddr=0x%08x exccause=%u reason=%u",
                g_crashDump.epc1, g_crashDump.stackBase, g_crashDump.excvaddr, g_crashDump.exccause, g_crashDump.reason);
#if CONFIG_IDF_TARGET_ARCH_XTENSA
        if(g_crashFrameValid) {
            const auto& f = g_crashFrame;
            cdebug_w(APPLICATION, "Application::reportCrashDump: Core  0 register dump:");
            cdebug_w(APPLICATION, "Application::reportCrashDump: PC      : 0x%08x  PS      : 0x%08x  A0      : 0x%08x  A1      : 0x%08x", f.pc, f.ps, f.a[0], f.a[1]);
            cdebug_w(APPLICATION, "Application::reportCrashDump: A2      : 0x%08x  A3      : 0x%08x  A4      : 0x%08x  A5      : 0x%08x", f.a[2], f.a[3], f.a[4], f.a[5]);
            cdebug_w(APPLICATION, "Application::reportCrashDump: A6      : 0x%08x  A7      : 0x%08x  A8      : 0x%08x  A9      : 0x%08x", f.a[6], f.a[7], f.a[8], f.a[9]);
            cdebug_w(APPLICATION, "Application::reportCrashDump: A10     : 0x%08x  A11     : 0x%08x  A12     : 0x%08x  A13     : 0x%08x", f.a[10], f.a[11], f.a[12], f.a[13]);
            cdebug_w(APPLICATION, "Application::reportCrashDump: A14     : 0x%08x  A15     : 0x%08x  SAR     : 0x%08x  EXCCAUSE: 0x%08x", f.a[14], f.a[15], f.sar, f.exccause);
            cdebug_w(APPLICATION, "Application::reportCrashDump: EXCVADDR: 0x%08x  LBEG    : 0x%08x  LEND    : 0x%08x  LCOUNT  : 0x%08x", f.excvaddr, f.lbeg, f.lend, f.lcount);
        }
        {
            char bt[sizeof(g_crashBacktrace) / sizeof(g_crashBacktrace[0]) * 11 + 16];
            size_t pos = 0;
            for(uint32_t i = 0; i < g_crashBacktraceDepth; ++i) {
                pos += m_snprintf(bt + pos, sizeof(bt) - pos, " 0x%08x", unsigned(g_crashBacktrace[i]));
            }
            if(g_crashBacktraceCorrupted) {
                m_snprintf(bt + pos, sizeof(bt) - pos, " |<-CORRUPTED");
            }
            cdebug_w(APPLICATION, "Application::reportCrashDump: Backtrace:%s", bt);
        }
#else
        cdebug_w(APPLICATION, "Application::reportCrashDump: Core  0 register dump:");
        cdebug_w(APPLICATION, "Application::reportCrashDump: MEPC    : 0x%08x  RA      : 0x%08x  SP      : 0x%08x", g_crashDump.epc1, g_crashDump.depc, g_crashDump.stackBase);
        cdebug_w(APPLICATION, "Application::reportCrashDump: MCAUSE  : 0x%08x  MTVAL   : 0x%08x", g_crashDump.exccause, g_crashDump.excvaddr);
#endif
        if(g_crashStackCount > 0) {
            cdebug_w(APPLICATION, "Application::reportCrashDump: Stack memory:");
            uint32_t addr = g_crashStackBase;
            for(uint32_t i = 0; i < g_crashStackCount; i += 8, addr += 32) {
                uint32_t w[8]{};
                memcpy(w, &g_crashStack[i], std::min<uint32_t>(8, g_crashStackCount - i) * sizeof(uint32_t));
                cdebug_w(APPLICATION, "Application::reportCrashDump: %08x: 0x%08x 0x%08x 0x%08x 0x%08x 0x%08x 0x%08x 0x%08x 0x%08x",
                        addr, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
            }
        }
        cdebug_w(APPLICATION, "Application::reportCrashDump: " ANSI_COLOR_YELLOW "*** END OF CORE DUMP ***" ANSI_COLOR_RESET);
    } else if(rtc_info != nullptr &&
              (rtc_info->reason == REASON_EXCEPTION_RST || rtc_info->reason == REASON_SOFT_WDT_RST || rtc_info->reason == REASON_WDT_RST)) {
        // Crash reset but nothing usable in flash: the panic handler most likely failed to
        // write the dump (e.g. image larger than the partition).
        cdebug_w(APPLICATION, "Application::reportCrashDump: " ANSI_COLOR_YELLOW "*** CRASH REBOOT DETECTED *** reason=" ANSI_COLOR_CYAN "%u" ANSI_COLOR_YELLOW ", no core dump found (partition " ANSI_COLOR_CYAN "%u" ANSI_COLOR_YELLOW " bytes, dump may not have fit)" ANSI_COLOR_RESET,
                rtc_info->reason, g_coreDumpPartSize);
    }
    return;
#endif

    // Fallback if no full RTC dump was available
    if(!fullDumpReported && rtc_info != nullptr &&
       (rtc_info->reason == REASON_EXCEPTION_RST ||
        rtc_info->reason == REASON_SOFT_WDT_RST  ||
        rtc_info->reason == REASON_WDT_RST)) {

        cdebug_w(APPLICATION, "Application::reportCrashDump: " ANSI_COLOR_YELLOW "*** CRASH REBOOT DETECTED ***" ANSI_COLOR_RESET);
        cdebug_w(APPLICATION, "Application::reportCrashDump: " ANSI_COLOR_YELLOW "pc=0x" ANSI_COLOR_CYAN "%08x" ANSI_COLOR_YELLOW " excvaddr=0x" ANSI_COLOR_CYAN "%08x" ANSI_COLOR_YELLOW " reason=" ANSI_COLOR_CYAN "%u" ANSI_COLOR_YELLOW " exccause=" ANSI_COLOR_CYAN "%u" ANSI_COLOR_RESET,
                rtc_info->epc1, rtc_info->excvaddr, rtc_info->reason, rtc_info->exccause);
        cdebug_w(APPLICATION, "Application::reportCrashDump: " ANSI_COLOR_YELLOW "epc2=0x" ANSI_COLOR_CYAN "%08x" ANSI_COLOR_YELLOW " epc3=0x" ANSI_COLOR_CYAN "%08x" ANSI_COLOR_RESET,
                rtc_info->epc2, rtc_info->epc3);
    }
}

void Application::restart()
{
	static bool gracefulRestartInProgress = false;

	cdebug_i(APPLICATION, "Application::restart: " ANSI_COLOR_BLUE "Application::restart" ANSI_COLOR_RESET);
	if(network.isApActive()) {
		network.stopAp();
		_systimer.initializeMs(500, TimerDelegate(&Application::restart, this)).startOnce();
		return;
	}

	if(!gracefulRestartInProgress) {
		gracefulRestartInProgress = true;
		stopServices();
		// Give network stacks a short window to process close callbacks cleanly.
		_systimer.initializeMs(250, TimerDelegate(&Application::restart, this)).startOnce();
		return;
	}

	System.restart();
}

void Application::reset()
{
	cdebug_i(APPLICATION, "Application::reset: " ANSI_COLOR_BLUE "Application::reset" ANSI_COLOR_RESET);
	//cfg.reset();
	rgbwwctrl.colorReset();
	network.forgetWifi();
	delay(500);
	restart();
}

void Application::forget_wifi_and_restart()
{
	cdebug_i(APPLICATION, "Application::forget_wifi_and_restart: " ANSI_COLOR_BLUE "Application::forget_wifi_and_restart" ANSI_COLOR_RESET);
	network.forgetWifi();
	_systimer.initializeMs(500, TimerDelegate(&Application::restart, this)).startOnce();
}

#ifndef SMING_RELEASE
void Application::crash()
{
	debug_e("Application::crash: deliberate null-pointer store");
	*static_cast<volatile uint32_t*>(nullptr) = 0xDEADBEEF;
}
#endif

bool Application::delayedCMD(String cmd, int delay)
{
	cdebug_i(APPLICATION, "Application::delayedCMD: " ANSI_COLOR_BLUE "Application::delayedCMD cmd: " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE " - delay: " ANSI_COLOR_CYAN "%i" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, cmd.c_str(), delay);
	if(cmd.equals(F("reset"))) {
		wsBroadcast(F("notification"), F("Controller will reset and restart"));
		wsBroadcast(F("webapp_cmd"), F("reload"));
		telemetryClient.log(F("delaycmd reset"));
		_systimer.initializeMs(delay, TimerDelegate(&Application::reset, this)).startOnce();
	} else if(cmd.equals(F("restart"))) {
		wsBroadcast(F("notification"), F("Controller will restart"));
		wsBroadcast(F("webapp_cmd"), F("reload"));
		telemetryClient.log(F("delaycmd restart"));
		_systimer.initializeMs(delay, TimerDelegate(&Application::restart, this)).startOnce();
	} else if(cmd.equals(F("clear_ota_restart"))) {
		cdebug_i(APPLICATION, "Application::delayedCMD: " ANSI_COLOR_BLUE "clearing OTA status before restart" ANSI_COLOR_RESET);
		ota.saveStatus(OTASTATUS::OTA_NOT_UPDATING);
		wsBroadcast(F("notification"), F("Controller will restart (OTA status cleared)"));
		wsBroadcast(F("webapp_cmd"), F("reload"));
		telemetryClient.log(F("delaycmd clear_ota_restart"));
		_systimer.initializeMs(delay, TimerDelegate(&Application::restart, this)).startOnce();
	} else if(cmd.equals(F("stopap"))) {
		wsBroadcast(F("notification"), F("Controller will disable the access point"));
		network.stopAp(2000);
	} else if(cmd.equals(F("forget_wifi"))) {
		wsBroadcast(F("notification"), F("Controller will reset wifi settings"));
		_systimer.initializeMs(delay, TimerDelegate(&AppWIFI::forgetWifi, &network)).startOnce();
	} else if(cmd.equals(F("forget_wifi_and_restart"))) {
		wsBroadcast(F("notification"), F("Controller will reset wifi settings and restart"));
		network.forgetWifi();
		wsBroadcast(F("webapp_cmd"), F("reload"));
		_systimer.initializeMs(delay, TimerDelegate(&Application::forget_wifi_and_restart, this)).startOnce();
	} else if(cmd.equals(F("umountfs"))) {
		//umountfs();
	} else if(cmd.equals(F("mountfs"))) {
		//
	} else if(cmd.equals(F("switch_rom"))) {
		wsBroadcast(F("notification"), F("Controller will switch to other rom"));
		wsBroadcast(F("webapp_cmd"), F("reload"));
		telemetryClient.log(F("delaycmd switch_rom"));
		_systimer.initializeMs(delay, TimerDelegate(&Application::switchRom, this)).startOnce();
	} else if(cmd.equals(F("forget_controllers"))){
		app.controllers->forgetControllers();
		wsBroadcast(F("notification"), F("Controller list cleared"));
#ifndef SMING_RELEASE
	} else if(cmd.equals(F("crash"))) {
		// Debug builds only: deliberately fault to exercise the crash-report path.
		cdebug_w(APPLICATION, "Application::delayedCMD: " ANSI_COLOR_YELLOW "deliberate crash requested" ANSI_COLOR_RESET);
		telemetryClient.log(F("delaycmd crash"));
		_systimer.initializeMs(delay, TimerDelegate(&Application::crash, this)).startOnce();
#endif
	}else {
		return false;
	}
	return true;
}

bool Application::mountfs(int slot)
{
	/*
    *
    * need a new mount method for the transitional time when the data file
    * system could be spiffs or LitleFS
    *
    */

	/*
     * data file system (SPIFFS/LittleFS on the flash device). On Host this runs
     * against the emulated flash backing file, so the same LittleFS code path is
     * exercised as on the target instead of the host-OS passthrough.
     */

#ifdef ARCH_ESP8266
	// Only ESP8266 devices that predate the LittleFS migration can still have SPIFFS partitions.
	auto part = Storage::findPartition(F("spiffs") + String(slot));
	if(part) {
		cdebug_i(APPLICATION, "Application::mountfs: " ANSI_COLOR_BLUE "mouting spiffs partition " ANSI_COLOR_CYAN "%i" ANSI_COLOR_BLUE " at " ANSI_COLOR_CYAN "%x" ANSI_COLOR_BLUE ", length " ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, slot, part.address(), part.size());
		_fs_mounted = spiffs_mount(part);
		return _fs_mounted;
	}
	part = Storage::findPartition(F("lfs0"));
#else
	auto part = Storage::findPartition(F("lfs0"));
#endif
	if(part) {
		cdebug_i(APPLICATION, "Application::mountfs: " ANSI_COLOR_BLUE "mouting primary littlefs partition at " ANSI_COLOR_CYAN "%x" ANSI_COLOR_BLUE ", length " ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, part.address(), part.size());
		if(lfs_mount(part)) {
			_fs_mounted = true;
			return _fs_mounted;
		} else {
			auto secondary = Storage::findPartition(F("lfs1"));
			if(!secondary) {
				cdebug_e(APPLICATION, "Application::mountfs: " ANSI_COLOR_RED "primary partition mount failed and secondary lfs partition was not found" ANSI_COLOR_RESET);
				_fs_mounted = false;
				return _fs_mounted;
			}
			cdebug_e(APPLICATION, "Application::mountfs: " ANSI_COLOR_RED "primary partition mount failed, mounting secondary lfs partition  at " ANSI_COLOR_CYAN "%x" ANSI_COLOR_RED ", length " ANSI_COLOR_CYAN "%d" ANSI_COLOR_RED "" ANSI_COLOR_RESET,
					secondary.address(), secondary.size());
			_fs_mounted = lfs_mount(secondary);
			return _fs_mounted;
		};
	}
	cdebug_i(APPLICATION, "Application::mountfs: " ANSI_COLOR_BLUE "partition is neither spiffs nor lfs" ANSI_COLOR_RESET);
	_fs_mounted = false;
	return _fs_mounted;

}

void Application::listFiles()
{
	Directory dir;
	if(dir.open()) {
		while(dir.next()) {
			cdebug_i(APPLICATION, "Application::listFiles: " ANSI_COLOR_CYAN " %s" ANSI_COLOR_RESET, dir.stat().name);
		}
	}
	cdebug_i(APPLICATION,  "Application::listFiles: " ANSI_COLOR_CYAN "%i" ANSI_COLOR_BLUE " files found" ANSI_COLOR_RESET, dir.count());
}

void Application::umountfs()
{
	/*
    debug_i(ANSI_COLOR_BLUE "Application::umountfs" ANSI_COLOR_RESET);
    auto part = Storage::findPartition(F("spiffs")+String(slot));
    if (part){
        debug_i(ANSI_COLOR_BLUE "unmouting spiffs partition " ANSI_COLOR_CYAN "%i" ANSI_COLOR_BLUE " at " ANSI_COLOR_CYAN "%x" ANSI_COLOR_BLUE ", length " ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, slot,part.address(), part.size());
        return spiffs_unmount(part);
    }else{
        part = Storage::findPartition(F("littlefs")+String(slot));
        if(part){
            debug_i(ANSI_COLOR_BLUE "mouting littlefs partition " ANSI_COLOR_CYAN "%i" ANSI_COLOR_BLUE " at " ANSI_COLOR_CYAN "%x" ANSI_COLOR_BLUE ", length " ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, slot,part.address(), part.size());
            return true;
            //lfs doesn't seem to define umount
            //return lfs_umount(part);
        }
        debug_i(ANSI_COLOR_BLUE "partition is neither spiffs nor lfs" ANSI_COLOR_RESET);
    }
    */
}
#if defined(ARCH_ESP8266) || defined(ESP32) || defined(ARCH_HOST)
void Application::switchRom()
{
	//ToDo - rewrite to use ota.getRunningPartition() and ota.getNextBootPartition()
	cdebug_i(APPLICATION, "Application::switchRom: " ANSI_COLOR_BLUE "Application::switchRom" ANSI_COLOR_RESET);
	app.ota.doSwitch();
}
#else
void Application::switchRom(){}
#endif

int Application::getRomSlot()
{
	auto partition = app.ota.getRomPartition();
	uint8_t slot;
	if(partition.name() == F("rom1")) {
		slot = 1;
	} else {
		slot = 0;
	}
	return slot;
}

/*
*	send a jsonrpc message from a fully constructed JsonRpcMessage object string
*/
void Application::wsBroadcast(const String& message)
{
    size_t length = message.length();
    if(length > MAX_LOG_LINE_SIZE) length = MAX_LOG_LINE_SIZE;

    app.webserver.wsSendBroadcast(message.c_str(), length);
}

/*
*	build a jsonrpc message from a command and a parameters string
*/
void Application::wsBroadcast(String cmd, String message)
{
	auto& codec = rpcCodec();
	Jsonrpc::Root root(codec.db());
	if(auto update = root.update()) {
		auto event = update.toMessageEvent();
		event.setMessage(message);
	}
	String jsonStr;
	if(codec.render({0, JsonRPC::Message::Kind::notification, cmd}, root.asMessageEvent(), jsonStr)) {
		wsBroadcast(jsonStr);
	}
}

void Application::wsBroadcast(const String& cmd, const JsonObject& params)
{
	if(cmd == F("wifi_status")) {
		auto& codec = rpcCodec();
		Jsonrpc::Root root(codec.db());
		if(auto update = root.update()) {
			auto wifi = update.toWifiStatus();
			if(params.containsKey(F("message"))) {
				wifi.setMessage(params[F("message")] | "");
			}
			if(params.containsKey(F("station"))) {
				JsonObject station = params[F("station")].as<JsonObject>();
				auto s = wifi.station;
				s.setConnected(station[F("connected")] | false);
				s.setSsid(station[F("ssid")] | "");
				s.setDhcp(station[F("dhcp")] | false);
				s.setIp(station[F("ip")] | "");
				s.setNetmask(station[F("netmask")] | "");
				s.setGateway(station[F("gateway")] | "");
				s.setMac(station[F("mac")] | "");
			}
			if(params.containsKey(F("ap"))) {
				JsonObject ap = params[F("ap")].as<JsonObject>();
				auto a = wifi.ap;
				a.setEnabled(ap[F("enabled")] | false);
				a.setSsid(ap[F("ssid")] | "");
				a.setIp(ap[F("ip")] | "");
			}
		}
		String jsonStr;
		if(codec.render({0, JsonRPC::Message::Kind::notification, cmd}, root.asWifiStatus(), jsonStr)) {
			wsBroadcast(jsonStr);
			return;
		}
	} else if(cmd == F("transition_finished")) {
		auto& codec = rpcCodec();
		Jsonrpc::Root root(codec.db());
		if(auto update = root.update()) {
			auto finished = update.toTransitionFinished();
			finished.setName(params[F("name")] | "");
			finished.setRequeued(params[F("requeued")] | false);
		}
		String jsonStr;
		if(codec.render({0, JsonRPC::Message::Kind::notification, cmd}, root.asTransitionFinished(), jsonStr)) {
			wsBroadcast(jsonStr);
			return;
		}
	} else if(cmd == F("clock_slave_status")) {
		auto& codec = rpcCodec();
		Jsonrpc::Root root(codec.db());
		if(auto update = root.update()) {
			auto status = update.toClockSlaveStatus();
			status.setOffset(params[F("offset")] | 0);
			status.setCurrentInterval(params[F("current_interval")] | 0);
		}
		String jsonStr;
		if(codec.render({0, JsonRPC::Message::Kind::notification, cmd}, root.asClockSlaveStatus(), jsonStr)) {
			wsBroadcast(jsonStr);
			return;
		}
	} else if(cmd == F("keep_alive")) {
		auto& codec = rpcCodec();
		Jsonrpc::Root root(codec.db());
		if(auto update = root.update()) {
			update.toKeepAlive();
		}
		String jsonStr;
		if(codec.render({0, JsonRPC::Message::Kind::notification, cmd}, root.asKeepAlive(), jsonStr)) {
			wsBroadcast(jsonStr);
			return;
		}
	} else if(cmd == F("color_event")) {
		auto& codec = rpcCodec();
		Jsonrpc::Root root(codec.db());
		if(auto update = root.update()) {
			auto color = update.toColor();
			if(params.containsKey(F("raw"))) {
				auto raw = color.toRaw();
				JsonVariant rawValue = params[F("raw")];
				if(rawValue.is<JsonArray>()) {
					auto indexed = raw.toRawIndexed();
					for(JsonVariant value : rawValue.as<JsonArray>()) {
						indexed.addItem(value | 0);
					}
				} else {
					auto named = raw.toRawNamed();
					auto p = rawValue.as<JsonObject>();
					named.setR(p[F("r")] | 0);
					named.setG(p[F("g")] | 0);
					named.setB(p[F("b")] | 0);
					named.setWw(p[F("ww")] | 0);
					named.setCw(p[F("cw")] | 0);
				}
			} else if(params.containsKey(F("hsv"))) {
				auto hsv = color.toHsv();
				auto p = params[F("hsv")].as<JsonObject>();
				hsv.setH(p[F("h")] | 0.0f);
				hsv.setS(p[F("s")] | 0.0f);
				hsv.setV(p[F("v")] | 0.0f);
				hsv.setCt(p[F("ct")] | 0);
			}
		}
		String jsonStr;
		if(codec.render({0, JsonRPC::Message::Kind::notification, cmd}, root.asColor(), jsonStr) &&
		   normalizeRawUnionForWire(jsonStr)) {
			wsBroadcast(jsonStr);
			return;
		}
	}

	auto& codec = rpcCodec();
	Jsonrpc::Root root(codec.db());
	String jsonStr;
	if(cmd == F("notification") || cmd == F("webapp_cmd")) {
		if(auto update = root.update()) {
			update.toMessageEvent().setMessage(params[F("message")] | "");
		}
		if(codec.render({0, JsonRPC::Message::Kind::notification, cmd}, root.asMessageEvent(), jsonStr)) {
			wsBroadcast(jsonStr);
		}
		return;
	}
	if(cmd == F("ota_status")) {
		if(auto update = root.update()) {
			auto status = update.toOtaStatus();
			status.setStatus(params[F("status")] | 0);
			status.setMessage(params[F("message")] | "");
		}
		if(codec.render({0, JsonRPC::Message::Kind::notification, cmd}, root.asOtaStatus(), jsonStr)) {
			wsBroadcast(jsonStr);
		}
		return;
	}
	if(cmd == F("webapp_ota_status")) {
		if(auto update = root.update()) {
			auto status = update.toWebappOtaStatus();
			status.setState(params[F("state")] | "");
			status.setFile(params[F("file")] | 0);
			status.setTotal(params[F("total")] | 0);
			status.setFilePath(params[F("file_path")] | "");
			status.setVersion(params[F("version")] | "");
			status.setLastStatus(params[F("last_status")] | "");
			status.setInProgress(params[F("in_progress")] | false);
		}
		if(codec.render({0, JsonRPC::Message::Kind::notification, cmd}, root.asWebappOtaStatus(), jsonStr)) {
			wsBroadcast(jsonStr);
		}
		return;
	}
	cdebug_w(APPLICATION, "Application::wsBroadcast: " ANSI_COLOR_YELLOW "Unsupported schema-driven websocket event: %s" ANSI_COLOR_RESET, cmd.c_str());
}

void Application::onCommandRelay(const String& method, const JsonObject& params)
{
	cdebug_i(APPLICATION, "Application::onCommandRelay: " ANSI_COLOR_BLUE "Application::onCommandRelay" ANSI_COLOR_RESET);
	AppConfig::Sync sync(*cfg);
	if(sync.getCmdMasterEnabled())
		mqttclient.publishCommand(method, params);
}

void Application::onCommandRelay(const String& method, const String& rpcMessage)
{
	(void)method;
	AppConfig::Sync sync(*cfg);
	if(sync.getCmdMasterEnabled()) {
		mqttclient.publishCommandJson(rpcMessage);
	}
}

void Application::onButtonTogglePressed(int pin)
{
	/*
	uint32_t now = millis();
	uint32_t diff = now - _lastToggles[pin];
	debug_i(ANSI_COLOR_BLUE "Application::onButtonTogglePressed" ANSI_COLOR_RESET);
	AppConfig::General general(*cfg);
	if(diff > (uint32_t)general.getButtonsDebounceMs()) { // debounce
		debug_i(ANSI_COLOR_BLUE "Button " ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE " pressed - toggle" ANSI_COLOR_RESET, pin);
		rgbwwctrl.toggle();
		_lastToggles[pin] = now;
	} else {
		debug_d("Button press ignored by debounce. Diff: %d Debounce: %d", diff, general.getButtonsDebounceMs());
	}
	*/
}

void Application::pollResetButton()
{
    if (_clearPin < 0) return;

	if (digitalRead(_clearPin) == (_clearActiveLow ? LOW : HIGH)) {
		_clearHoldCounter++;

        // 30 ticks * 100ms = 3000ms (3 seconds)
		if (_clearHoldCounter >= 30) {
            cdebug_w(APPLICATION, "Application::pollResetButton: " ANSI_COLOR_YELLOW "Emergency ROM Switch triggered via Reset Pin!" ANSI_COLOR_RESET);

            // Reset counter to prevent multiple triggers (though we reboot anyway)
			_clearHoldCounter = 0;

            // Visual feedback
            for(int i = 0; i < 4; i++) {
                rgbwwctrl.toggle();
                delay(250);
            }

            switchRom();
            delayedCMD(F("restart"),1000);
        }
    } else {
        // Button released, reset counter
		_clearHoldCounter = 0;
    }
}

uint32_t Application::getUptime()
{
	return+_uptimeSeconds;
}
