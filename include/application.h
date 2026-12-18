/*
 * @file
 * @author  Patrick Jahns http://github.com/patrickjahns
 *          Peter Jakobs http://github.com/pljakobs
 *
 * @section LICENSE
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 3 of
 * the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * General Public License for more details at
 * https://www.gnu.org/copyleft/gpl.html
 *
 * @section DESCRIPTION
 *
 */
#pragma once
#include <RGBWWCtrl.h>
#include <FlashString/Stream.hpp>
#include <pins.h>
#include <otaupdate.h>
#include <webappota.h>
#include <controllers.h>
#include <mdnsHandler.h>
#include <virtuallight.h>
#include <vector>
#if HAS_AS7341_EXTENSION
#include <as7341_extension.h>
#endif
#if HAS_INA219_EXTENSION
#include <ina219_extension.h>
#endif
#if STATUS_DISPLAY
#include <statusDisplay.h>
#endif
#ifndef SMING_RELEASE
#include <udpSyslogStream.h>
#endif



static const char* fw_git_version = GITVERSION;
static const char* fw_git_date = GITDATE;
static const char* sming_git_version = SMING_VERSION;

class Api;


// main forward declarations
class Application {

public:
    ~Application();

    void init();
    void initButtons();
    bool validateHardwareInputs(const HardwareInputs& inputs, String& error) const;
    bool configureHardwareInputs(String& error);
    std::unique_ptr<FSTR::Stream> hardwareCatalogSeedStream() const;
    RGBWWLed* getLight(int32_t index, String& error) const;

    void startServices();
    void startNetworkServices();
    void stopServices();

    void reset();
    void restart();
    void forget_wifi_and_restart();
#ifndef SMING_RELEASE
    void crash();
#endif
    bool delayedCMD(String cmd, int delay);

    void wsBroadcast(const String& message);
    void wsBroadcast(String cmd, String message);
    void wsBroadcast(const String& cmd, const JsonObject& params);

    void listSpiffsPartitions();
    
    bool mountfs(int slot);
    void umountfs();

    inline bool isFilesystemMounted() { return _fs_mounted; };
    inline bool isFirstRun() { return _first_run; };

    void checkRam();
    void reportCrashDump();

    // Crash-loop rollback guard: switch to the other boot partition after repeated quick crashes.
    void checkCrashLoop();
    void markFirmwareHealthy();

#if defined(ARCH_ESP8266) || defined(ARCH_ESP32)
    void readCrashDump();
#endif
#ifdef ARCH_ESP8266
    inline bool isTempBoot() { return _bootmode == MODE_TEMP_ROM; };
#else
    bool isTempBoot() { return false; };
#endif
    int getRomSlot();
    //inline int getBootMode() { return _bootmode; };
    void switchBootPartition();

    void onCommandRelay(const String& method, const JsonObject& json);
    void onCommandRelay(const String& method, const String& rpcMessage);
    //void onWifiConnected(const String& ssid);
    
    void onButtonTogglePressed(int pin);

    uint32_t getUptime();
    void uptimeCounter();
    size_t getFreeHeapSize();
    size_t getMaxFreeBlockSize();
    bool checkHeap(uint32_t minHeap);
    size_t getMinimumHeapUptime() { return _minimumHeapUptime; }
    size_t getMinimumHeap10min() { return _minimumHeap10min; }
    size_t getHeapLowErrUptime() { return _HeapLowErrUptime; }
    size_t getHeapLowErr10min() { return _HeapLowErr10min; }

#ifndef SMING_RELEASE
    /** Returns the current pre-network log buffer state (Buffering / Draining / Done). */
    UdpSyslogStream::PreNetState syslogPreNetState() const { return udpSyslogStream.preNetState(); }
#endif

public:
    AppWIFI network;
    ApplicationWebserver webserver;
#ifndef SMING_RELEASE
    UdpSyslogStream udpSyslogStream;
#endif
    APPLedCtrl rgbwwctrl;
    std::vector<VirtualLight> lights;
    std::unique_ptr<Api> api;
    std::unique_ptr<Controllers> controllers;
    
    ApplicationOTA ota;
    WebappOta webappOta;
    std::unique_ptr<AppConfig> cfg;
    std::unique_ptr<AppData> data;
    std::unique_ptr<Pins> socPins;
#if HAS_AS7341_EXTENSION
    std::unique_ptr<As7341Extension> as7341;
#endif
#if HAS_INA219_EXTENSION
    std::unique_ptr<Ina219Extension> ina219;
#endif


    
    EventServer eventserver;
    AppMqttClient mqttclient;
    TelemetryClient telemetryClient;
    JsonProcessor jsonproc;
    mdnsHandler mdnsService;
    NtpClient* pNtpclient = nullptr;

        // debug counters
    uint32_t _mDNS_received = 0;
    uint32_t _mDNS_replies = 0;
    struct rst_info* rtc_info;

    String sanitizeName(const String& input){
        String result = input;
        for (int i = 0; i < result.length(); i++) {
            if (result[i] == '_') {
                result[i] = '-';
            }
        }
        return result;
    }

    uint8_t getCpuPercent()
    {
        return cpuPercent;
    }

private:
    String inputsSignature() const;
    void pollButtons();
    struct InputState {
        bool sample = false;
        bool pressed = false;
        uint32_t changedAt = 0;
    };
    HardwareInputs _hardwareInputs;
    std::vector<InputState> _buttonStates;
    String _inputsSignature;
    Timer _buttonPollTimer;
    unsigned _clearHoldCounter = 0;
    bool _clearActiveLow = true;
    void loadbootinfo();
    void listFiles();
    void logRestart();
    void pollResetButton();
    void sendTelemetry();

    Timer _systimer;
    int _bootmode = 0;
    int _romslot = 0;
    bool _first_run = false;
    bool _fs_mounted = false;
    bool _run_after_ota = false;

    uint8_t cpuPercent=0;

    Timer _uptimetimer;
    Timer _checkRamTimer;
    Timer _sendTelemetryTimer;
    Timer _resetPinTimer;
    Timer _crashHealthyTimer;

#if STATUS_DISPLAY
    std::unique_ptr<StatusDisplay> statusDisplay;
    Timer statusDisplayTimer;
#endif

    uint32_t _uptimeSeconds   = 0;
    size_t _minimumHeapUptime = 0x80000;
    size_t _minimumHeap10min  = 0x80000;
    size_t _HeapLowErrUptime  = 0;
    size_t _HeapLowErr10min   = 0;
    size_t _minMaxFreeBlock   = 0x80000;

    int _clearPin = -1;

    bool _reboot_reported=false;
};
// forward declaration for global vars
extern Application app;
