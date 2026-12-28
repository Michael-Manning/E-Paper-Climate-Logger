#include <Arduino.h>
#include <SPI.h>
#include <Wire.h>
#include <driver/adc.h>
#include <stdint.h>

#include "MAssert.h"
#include "app.h"
#include "buttons.h"
#include "debugLog.h"
#include "drivers/DS3231.h"
#include "drivers/EEPROM.h"
#include "drivers/SHT45.h"
#include "drivers/display.h"
#include "pinout.h"
#include "platform.h"
#include "power.h"
// #include "timer_setter.h"
#include "Constants.h"
#include "bitmaps.h"

#include "esp_sleep.h"
#include <esp_timer.h>
#include "driver/rtc_io.h"
#include <Fonts/FreeMonoBold12pt7b.h>


bool debugLogUSBConnected = false;

unsigned long time_start_ms;
unsigned long time_now_s;
#define COLORED 0
#define UNCOLORED 1

constexpr uint32_t _lightSleepInactivityThreshold_ms = 1000;         // 1s
constexpr uint32_t _deepSleepInactivityThreshold_ms = 10000;         // 10s
constexpr uint32_t _extendedDeepSleepInactivityThreshold_ms = 30000; // 30s

using namespace plt;

namespace {
    
EEPROM eeprom;
DS3231 _clock;
Display _display;
App app;

GlobalState globalState = {};

uint32_t lightSleepInactivityTimer_ms = 0;
uint32_t deepSleepInactivityTimer_ms = 0;
uint32_t programStartTimer_ms = 0;
uint32_t clockReadTimer_ms = 0;

// Indicates the last wake up was specifically caused by pressing the power button while the night screen was shown.
// This is needed to prevent the menu from being shown before the standard display.
bool manualWakeUpFromNightScreen = false;


constexpr uint32_t GetLightSleepInactivityThreshold_ms()
{
    return _lightSleepInactivityThreshold_ms;
}
uint32_t GetDeepSleepInactivityThreshold_ms()
{
    // When the view data screen is open, use a longer timeout.
    if(app.getState() == State::ViewData || app.getState() == State::EReader)
        return _extendedDeepSleepInactivityThreshold_ms;
    return _deepSleepInactivityThreshold_ms;
}


}  // namespace


void on_error(const char* cond, const char* file, int line) {
   Serial.printf("ERROR: assertion failed (%s) -- %s line: %d\n", cond, file, line);
}

void resetInactivity(){
    uint64_t now = millis(); 
    deepSleepInactivityTimer_ms  = now;
    lightSleepInactivityTimer_ms = now;
}

void configurePins() {
   // EXT1 wake sources use the RTC pin mux. Return them to the digital GPIO
   // block before configuring and polling them as ordinary inputs.
   rtc_gpio_deinit((gpio_num_t)pins::menuBtn);
   rtc_gpio_deinit((gpio_num_t)pins::powerBtn);
   rtc_gpio_deinit((gpio_num_t)pins::clockAlarm);
   rtc_gpio_deinit((gpio_num_t)pins::fuelGaugeGPIO);

   setPinMode(pins::menuBtn, PinMode::Input_Pullup);
   setPinMode(pins::powerBtn, PinMode::Input);
   setPinMode(pins::powerKill, PinMode::Input);
   setPinMode(pins::USBDetect, PinMode::Input);
   setPinMode(pins::fuelGaugeGPIO, PinMode::Input);
   setPinMode(pins::chargeStatus, PinMode::Input_Pullup);
   setPinMode(pins::clockAlarm, PinMode::Input);
}

void configureRTC() {
   DS3231::Control c;
   c.bits.disableOscillator = 0;
   c.bits.squareWaveEnable = 0;
   c.bits.convertTemperature = 0;
   c.bits.interruptControl = 1;
   c.bits.alarm2InterruptEnable = 0;
   c.bits.alarm1InterruptEnable = 1;
   _clock.SetControl(c);

   _clock.SetAlarm1(0);
}

void loadClimateDate(){
    int loadRange = 60;

    switch (globalState.currentSettings.graphRange)
    {
    case GraphRange::_10Minutes :
        loadRange = 10;
        break;
    case GraphRange::_20Minutes :
        loadRange = 20;
        break;
    case GraphRange::_30Minutes :
        loadRange = 30;
        break;
    case GraphRange::_60Minutes :
        loadRange = 60;
        break;
    default:
        break;
    }

    uint16_t requestAmount = globalState.currentHeader.dataCount < loadRange ? globalState.currentHeader.dataCount : loadRange; 

    uint16_t actualCount;
    eeprom.GetClimateSamples(
        globalState.currentHeader, 
        globalState.climateHistory.data(),  
        requestAmount,
        0,
        actualCount
    );
    globalState.historyEnd = 0;
    globalState.historyStart = actualCount;
}

void handleDeadBattery(bool displayCold, bool shouldFullResetDisplay){
    globalState.currentHeader.shutDownReason = ShutDownReason::LowBattery;
                
    // if the device dies while it's already cold, there's nothing we can do. Just shut down.
    // Don't bother refreshing the screen if EEPROM indicates it's already being shown.
    if(displayCold == false && globalState.currentHeader.displayingLowBattery == false)
    {  
        _display.Init(shouldFullResetDisplay, &globalState.currentHeader);
        
        _display.ForceFullNextRefresh();
        _display.StartRefresh();
        _display.d->setRotation(2);
        _display.d->fillScreen(GxEPD_WHITE);
        _display.d->drawBitmap(0, 0, bitmaps::dead_battery_screen, 200, 200, GxEPD_BLACK);
        _display.EndRefresh();

        globalState.currentHeader.displayingLowBattery = true;
        globalState.currentHeader.displayingCold = false;
        globalState.currentHeader.displayingNightMode = false;

        eeprom.StartNextStatusHeader(globalState.currentHeader);
        eeprom.UpdateStatusHeader(globalState.currentHeader);
        
        delay(50);
    }
    

    _display.ShutDown();
    power::ShutdownSystem();
}

void preHibernateTasks(){
    
    if(globalState.currentHeader.displayingCold)
        _display.ShutDown();
    else
        _display.Hibernate();
    
    // write to eeprom
    logl("updating header");
    if(power::USBConnected() && globalState.currentHeader.shutDownReason == ShutDownReason::FirmwareUpdate)
    {
        // probably never happens
        globalState.currentHeader.shutDownReason = ShutDownReason::FirmwareUpdate;
    }
    else{
        globalState.currentHeader.shutDownReason = ShutDownReason::Hibernate;
    }
    
    eeprom.UpdateStatusHeader(globalState.currentHeader);

    if(debugLogUSBConnected){
        logl("going back to sleep...");
        delay(200);
    }
}

static bool isNightHours(const DateTime& t){
    // nightModeHourStart > nightModeHourEnd means the range wraps midnight (e.g. 23:00 - 06:00)
    if(Constants::nightModeHourStart > Constants::nightModeHourEnd)
        return t.Hour >= Constants::nightModeHourStart || t.Hour < Constants::nightModeHourEnd;
    else
        return t.Hour >= Constants::nightModeHourStart && t.Hour < Constants::nightModeHourEnd;
}

// when woken up by alarm, just quickly update then screen then go back to sleep;
void doAlarmRoutine(bool updateDisplay){
    _clock.ClearAlarm1();
    if(updateDisplay)
        app.handle(globalState);
    preHibernateTasks();
    power::HibernateSystem();
}

void setup() {
    // Read the wake registers before configurePins() returns the EXT1 pads from
    // the RTC controller to the normal GPIO controller.  On some ESP32-S3
    // revisions deinitializing the RTC pads first loses the per-pin wake
    // information that distinguishes the power button from the other sources.
    esp_sleep_wakeup_cause_t wakeupCause = esp_sleep_get_wakeup_cause();
    uint64_t deepWakeupPins = esp_sleep_get_ext1_wakeup_status();

    configurePins();
    power::LatchOnOffController();
    setCpuFrequencyMhz(80);

    bool wasHibernating = wakeupCause != ESP_SLEEP_WAKEUP_UNDEFINED;
    bool returnToSleepAfterNonInteractiveWake = false;
    Wire.begin(pins::SDA, pins::SCL, 400000);

    // climate is priority because the MCU will heat up the board the longer it is on
    for (int i = 0; i < 5; i++)
    {
        // idk why, but sometimes it takes more than one try to get valid data from the SHT45
        if(globalState.lastClimateReading.humidity_raw != 0.0f)
            break;  
        getClimate(globalState.lastClimateReading); 
    }
    
    // display is near lower limit of operational temperature
    bool displayCold = globalState.lastClimateReading.Temperature_c() < Constants::lowTemperatureDisplayThreshold_C;

    Serial.begin();
    debugLogUSBConnected = power::USBConnected() && LoggerEnabled;

    // need this delay or the first messages are not recieved by my computer
    if(debugLogUSBConnected)
        delay(4000);
    
    if(wasHibernating)
        logl("Woke up from hibernation");
    else
        logl("Powered on");
    
    DateTime now;
    now = _clock.Read();
    
    // should be persistent, but it doesn't hurt to configure the alarm
    bool alarmWasSet = _clock.CheckAlarm();
    configureRTC();
    _clock.ClearAlarm1();
        
    PowerStatus ps;
    power::GetPowerStatus(ps);

    if (power::BatteryReconnected())
        power::ConfigureFuelGauge();

    globalState.currentTime = _clock.Read();

    app.eeprom = &eeprom;
    app.disp = &_display;
    app.clock = &_clock;
    app.globalState = &globalState;
    app.setState(State::StandardDisplay);

    // figure out what's going on
    {
        bool shouldFullResetDisplay = true;
        bool validState = eeprom.ValidateHeaderState();
        if(!validState){
            logl("header state invalid. Resetting..");
            eeprom.FactoryReset();
            eeprom.WriteSettings(DefaultSettings());
            app.setState(State::InvalidStateNotice);
        }
        
        auto res = eeprom.GetLastStatusHeader(globalState.currentHeader);

        // handle dead battery
        if(power::USBConnected() == false && (ps.batteryVoltage_mv <= Constants::lowBatteryThreshold_mv)){

            handleDeadBattery(displayCold, shouldFullResetDisplay);
            // unreachable code
        }
        globalState.currentHeader.displayingLowBattery = false;

        if(res == EEPROM::HeaderResult::ReadError){
            logl("failed to read EEPROM!");
            // ??? 
        }
        else{
            if(res == EEPROM::HeaderResult::NoHeadersFound){
                logl("EEPROM is empty. Starting new file");
                globalState.currentHeader = FreshHeader();
                power::ConfigureFuelGauge();
                eeprom.WriteSettings(DefaultSettings());
            }
            else {
                if(globalState.currentHeader.shutDownReason == ShutDownReason::Hibernate)
                {
                    logl("Last EEPROM header indicates hibernation");
                    globalState.currentHeader.shutDownReason = ShutDownReason::Unplanned;

                    // this was a healthy startup. Assume display is axxlready initialized
                    shouldFullResetDisplay = false;
                }
                else if(globalState.currentHeader.shutDownReason == ShutDownReason::PowerOff || globalState.currentHeader.shutDownReason == ShutDownReason::LowBattery)
                {
                    logl("Last EEPROM header indicates power cycle. Starting fresh header");
                    globalState.currentHeader = FreshHeader();
                    app.setState(State::WelcomeScreen);
                }
                else if(globalState.currentHeader.shutDownReason == ShutDownReason::FirmwareUpdate)
                {
                    logl("Last EEPROM header indicates firmware update.");
                    globalState.currentHeader.shutDownReason = ShutDownReason::FirmwareUpdate;

                    // updates cause multiple resets. After 4 full seconds of the CPU running without a reset, we can assume that the update has completed.
                    delay(4000);
                }
                else if(globalState.currentHeader.shutDownReason == ShutDownReason::Unplanned)
                {
                    logl("Last EEPROM header indicates unplanned shutdown");
                    app.setState(State::InvalidStateNotice);
                    globalState.currentHeader = FreshHeader();
                   eeprom.WriteSettings(DefaultSettings());
                }
                else{
                    MASSERT(false);
                    logf("unknown shutdown reason: %d", (int)globalState.currentHeader.shutDownReason);
                    eeprom.WriteSettings(DefaultSettings());
                }
            }

            logl("starting header");
            if(debugLogUSBConnected)
                delay(200);
            bool success = eeprom.StartNextStatusHeader(globalState.currentHeader);
            MASSERT(success);
            

            logl("updating header");
            if (debugLogUSBConnected)
               delay(200);
            success = eeprom.UpdateStatusHeader(globalState.currentHeader);
            MASSERT(success);
        }
        
        eeprom.ReadSettings(globalState.currentSettings);

        if(globalState.currentHeader.dataCount == 0 || alarmWasSet){
            eeprom.AddClimateSample(globalState.currentHeader, globalState.lastClimateReading);
        }

        bool displayingColdWarningScreen = false; // previus power cycle indicates the device screen has been too cold for some time already.
        if(displayCold){
            if(globalState.currentHeader.displayingCold == false){
                globalState.currentHeader.displayingCold = true;
                app.setState(State::LowTempWarning);
            }
            else{
                displayingColdWarningScreen = true; // can assume the display is already showing an underheat warning
            }
        }
        else {
            // reset the header flag once it warms back up
            if(globalState.currentHeader.displayingCold == true){
                globalState.currentHeader.displayingCold = false;
            }
        }

        _display.Init(shouldFullResetDisplay, &globalState.currentHeader);

        if(wasHibernating){
            if(alarmWasSet){
                logl("woke up due to alarm");
                
                if(power::USBConnected() == false){
                    // we woke up from our regular scheduled minute alarm. Do the normal routine and go back to sleep.
                    globalState.lastDeepWakeupCause = DeepWakeupCause::Alarm;
                    globalState.sleepIndicator = true;
                    
                    if(!displayingColdWarningScreen)
                        loadClimateDate();  

                    // if temperature dropped while night mode was active, clear the night mode flag
                    if(displayCold && globalState.currentHeader.displayingNightMode)
                        globalState.currentHeader.displayingNightMode = false;

                    // night screen: suppress display updates during configured night hours
                    if(!displayCold && globalState.currentSettings.nightScreen && isNightHours(globalState.currentTime)){
                        if(globalState.currentHeader.displayingNightMode){
                            // night screen already showing — skip display update, just record data and sleep
                            doAlarmRoutine(false);
                        } else {
                            // first entry into night mode — show night screen and persist the flag
                            app.setState(State::NightMode);
                            globalState.currentHeader.displayingNightMode = true;
                            doAlarmRoutine(true);
                        }
                        // unreachable: doAlarmRoutine calls HibernateSystem
                    }

                    bool shouldUpdateDisplay = !displayingColdWarningScreen;
                    if(shouldUpdateDisplay){
                        uint8_t intervalMinutes = 1;
                        switch(globalState.currentSettings.refreshInterval){
                            case RefreshInterval::_5Minutes:  intervalMinutes = 5;  break;
                            case RefreshInterval::_10Minutes: intervalMinutes = 10; break;
                            default: break;
                        }
                        shouldUpdateDisplay = (globalState.currentTime.Minute % intervalMinutes == 0);
                    }
                    doAlarmRoutine(shouldUpdateDisplay);
                    
                    // unreachable code due to deep sleep
                    return;
                }
                else if (
                    globalState.currentHeader.shutDownReason != ShutDownReason::FirmwareUpdate && 
                    globalState.currentHeader.shutDownReason != ShutDownReason::Unplanned && 
                    LoggerEnabled == false){

                    if(ps.Charging)
                        app.setState(State::ChargingScreen);
                }
            }
            else{
                const bool wokeByPower = deepWakeupPins & (1ULL << pins::powerBtn);
                const bool wokeByFuelGauge = deepWakeupPins & (1ULL << pins::fuelGaugeGPIO);

                if(wokeByPower)
                {
                    globalState.lastDeepWakeupCause = DeepWakeupCause::PowerButtonFromHibernate;
                    globalState.sleepIndicator = false;
                    logl("woke up due to power button");

                    // User activity leaves night mode and resumes the normal display.
                    if(globalState.currentHeader.displayingNightMode)
                        manualWakeUpFromNightScreen = true;
                    globalState.currentHeader.displayingNightMode = false;
                }
                else if(wokeByFuelGauge)
                {
                    globalState.lastDeepWakeupCause = DeepWakeupCause::FuelGaugeGPIOFromHibernate;
                    globalState.sleepIndicator = false;
                    logl("woke up due charge state change");
                    returnToSleepAfterNonInteractiveWake = true;
                }
                else{
                    globalState.lastDeepWakeupCause = DeepWakeupCause::UnknownFromHibernate;
                    globalState.sleepIndicator = false;
                    logl("woke up from unknown deep-sleep source");
                    returnToSleepAfterNonInteractiveWake = true;
                }

            }
        }
        else{

            if(alarmWasSet){
                // unlikely, but we don't want to take two climate samples if this is the case
                _clock.ClearAlarm1();
            }

            if(globalState.currentHeader.shutDownReason == ShutDownReason::FirmwareUpdate){
                globalState.lastDeepWakeupCause = DeepWakeupCause::FirmwareUpdate;
                app.setState(State::UpdateComplete);
            }
            else
                globalState.lastDeepWakeupCause = DeepWakeupCause::ButtonFromPowerOff;
        }

        // woke for reasons other than alarm, but too cold to drive the display. 
        // No point in doing anything so just go back to sleep
        if(displayCold){
            if(!displayingColdWarningScreen){
                // this is the first update since the temperature crossed the cold threshold, so we do a one time update to show the cold warning
                app.handle(globalState);
            }
            preHibernateTasks();
            power::HibernateSystem();
        }

        if(returnToSleepAfterNonInteractiveWake && !power::USBConnected()){
            preHibernateTasks();
            power::HibernateSystem();
        }
    }

    loadClimateDate();

    resetInactivity();
    programStartTimer_ms = millis();
}

constexpr uint8_t FirmwareUpdateNotifyByte = 0xC1;
bool downloadingFirmware = false;
void pollUSB() {
    if (Serial.available()) {

        int c = Serial.peek();
        
        // legacy: update the time over usb using timer sender application
        // if(c == TimeMessageStartByte){

        //     uint8_t hh, mm, ss;
        //     if (readTimeMessage(Serial, hh, mm, ss)) {
                
        //         DateTime dt;
        //         dt.Hour = hh;
        //         dt.Minute = mm;
        //         dt.Second = ss;
        //         _clock.Write(dt);
                
        //         char buf[20];
        //         GetTimeString24(buf, dt);
                
        //         Serial.printf("Time received: %s :D\n", buf);
                
        //         Serial.println(ss);
        //     }
        // }
        /*else*/ if(c == FirmwareUpdateNotifyByte){
            globalState.currentHeader.shutDownReason = ShutDownReason::FirmwareUpdate;
            eeprom.UpdateStatusHeader(globalState.currentHeader);           

            app.setState(State::DownloadingUpdate);
            app.handle(globalState); // finish updating screen before acknowledging

            Serial.read();

            // respond to updater script and confirm that we are good to proceed
            Serial.printf("ack\n");

            downloadingFirmware = true; 

            // safer to just wait for the updater to reset the device than to continue normal operation.
            delay(10000);
        }
    }
}

static inline uint64_t now_rtc_ms() {
    return (uint64_t)esp_timer_get_time() / 1000ULL; // includes light sleep time
}

// sleep until a button is pressed, a clock alarm, or screen hibernation timer expires
void doLightSleep(){

    rtc_gpio_pullup_en((gpio_num_t)pins::menuBtn);
    rtc_gpio_pulldown_dis((gpio_num_t)pins::menuBtn);

    // EXT1 ANY_LOW wakes immediately when any selected pin is already low.
    // Do not arm an asserted/stuck interrupt source, otherwise the wake loop
    // continually resets the inactivity timeout and prevents deep sleep.
    uint64_t wakeupPins = 0;
    if(getPinLevel(pins::powerBtn))
        wakeupPins |= (1ULL << pins::powerBtn);
    if(getPinLevel(pins::menuBtn))
        wakeupPins |= (1ULL << pins::menuBtn);
    if(getPinLevel(pins::clockAlarm))
        wakeupPins |= (1ULL << pins::clockAlarm);
    if(getPinLevel(pins::fuelGaugeGPIO))
        wakeupPins |= (1ULL << pins::fuelGaugeGPIO);

    esp_sleep_enable_ext1_wakeup(wakeupPins, ESP_EXT1_WAKEUP_ANY_LOW);

    // Configure timer wakeup after deep sleep timeout to go into a deeper sleep state
    esp_sleep_enable_timer_wakeup((GetDeepSleepInactivityThreshold_ms() - GetLightSleepInactivityThreshold_ms()) * 1000); // in microseconds

    if(power::USBConnected()){
        logl("Entering light sleep...");
        delay(100); // Ensure message is printed
    }

    const uint64_t sleep_start_ms = now_rtc_ms();
    esp_light_sleep_start();
    const uint64_t slept_ms = now_rtc_ms() - sleep_start_ms;

    uint64_t lightWakeupPins = esp_sleep_get_ext1_wakeup_status();

    // EXT1 leaves selected pads on the RTC pin mux after light sleep. Release
    // that mux before gpio_get_level() and the normal button debounce run.
    rtc_gpio_deinit((gpio_num_t)pins::menuBtn);
    rtc_gpio_deinit((gpio_num_t)pins::powerBtn);
    rtc_gpio_deinit((gpio_num_t)pins::clockAlarm);
    rtc_gpio_deinit((gpio_num_t)pins::fuelGaugeGPIO);
    setPinMode(pins::menuBtn, PinMode::Input_Pullup);
    setPinMode(pins::powerBtn, PinMode::Input);
    setPinMode(pins::clockAlarm, PinMode::Input);
    setPinMode(pins::fuelGaugeGPIO, PinMode::Input);

    bool btn1State = !getPinLevel(pins::menuBtn);
    bool btn2State = !getPinLevel(pins::powerBtn);

    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);

    esp_sleep_wakeup_cause_t wakeup_reason = esp_sleep_get_wakeup_cause();

    switch (wakeup_reason) {
    case ESP_SLEEP_WAKEUP_EXT1:{

        if (lightWakeupPins & (1ULL << pins::menuBtn))
            globalState.lastLightWakeupCause = LightWakeupCause::MenuButton;
        else if (lightWakeupPins & (1ULL << pins::powerBtn))
            globalState.lastLightWakeupCause = LightWakeupCause::PowerButton;
        else if(lightWakeupPins & (1ULL << pins::clockAlarm))
            globalState.lastLightWakeupCause = LightWakeupCause::ClockAlarm;
        else if(lightWakeupPins & (1ULL << pins::fuelGaugeGPIO))
            globalState.lastLightWakeupCause = LightWakeupCause::FuelGaugeGPIO;
        else
            globalState.lastLightWakeupCause = LightWakeupCause::Unknown_ext1;
        break;
    }
    case ESP_SLEEP_WAKEUP_TIMER:
        globalState.lastLightWakeupCause = LightWakeupCause::Timer;
        break;
    default:
        globalState.lastLightWakeupCause = LightWakeupCause::Unknown;
        break;
    }

    // compensate for millis() freezing during light sleep and advance deep sleep timer
    if (slept_ms > 0) {
        if (slept_ms > deepSleepInactivityTimer_ms) 
            deepSleepInactivityTimer_ms = 0;
        else 
            deepSleepInactivityTimer_ms -= slept_ms;
    }

    // EXT1 can wake on the LTC2954's minimum 32 ms interrupt pulse. By the
    // time the GPIO mux is restored that pulse may already be over, so using
    // only the live pin level loses short presses. Convert the latched wake
    // source into one button sample; the next loop supplies the release.
    const bool menuWake = globalState.lastLightWakeupCause == LightWakeupCause::MenuButton;
    const bool powerWake = globalState.lastLightWakeupCause == LightWakeupCause::PowerButton;
    const bool btn1Pressed = menuWake || btn1State;

    // Hard reset debounce because timer has been paused due to sleep. Seed it with the same
    // state as the button sample, otherwise contact bounce could register a second press.
    debounceButton1(btn1Pressed, millis(), true);
    updateButtonState(btn1Pressed, powerWake || btn2State, millis());

    // Only a real button press counts as user activity. Charge/fuel-gauge and
    // unknown interrupt activity must not keep the processor awake forever.
    if(globalState.lastLightWakeupCause == LightWakeupCause::MenuButton ||
       globalState.lastLightWakeupCause == LightWakeupCause::PowerButton){
        resetInactivity();
    }
}

uint32_t shutdownTimer = 0;
bool shuttingDown = false;
bool firstLoop = true;
bool chargingScreenDismissed = false;
bool previousUSBConnected = false;

void loop() {
    const bool usbConnected = power::USBConnected();
    debugLogUSBConnected = usbConnected && debugLogUSBConnected;

    if(usbConnected != previousUSBConnected){
        chargingScreenDismissed = false;
        previousUSBConnected = usbConnected;
    }

    bool btn1Filtered = debounceButton1(!getPinLevel(pins::menuBtn), millis(), false);
    updateButtonState(
        btn1Filtered,
        !getPinLevel(pins::powerBtn), // btn2 is already debounced by the LTC2954
        millis());
        
    // firmware updates cause multiple resets. Keep FirmwareUpdate reason until the
    // UpdateComplete screen is dismissed, which writes a clean reason to EEPROM.
    // The 10-second USB timeout below is a last-resort fallback.
    if(globalState.currentHeader.shutDownReason == ShutDownReason::FirmwareUpdate){
        if(power::USBConnected()){
            if(millis() - programStartTimer_ms > 10000){
                globalState.currentHeader.shutDownReason = ShutDownReason::Unplanned;
                eeprom.UpdateStatusHeader(globalState.currentHeader);
            }
        }
        // note: no else-branch here — if USB is disconnected the device will hibernate
        // via normal inactivity and preHibernateTasks() will handle the reason correctly.
    }

    if(firstLoop && getBtn2Down() == false &&
       globalState.lastDeepWakeupCause == DeepWakeupCause::PowerButtonFromHibernate){
        // It's possible to wake up the device via button press and then release it quickly enough before it gets
        // registered by the button state manager. So if we just woke up and we know the button was just pressed according
        // to the wakeup source, we should still perform the button action (which is to enter the main menu)

        // if the device was showing the night screen, we actually want to show the standard diplay instead of skipping straight to the menu.
        if(manualWakeUpFromNightScreen == false)
            app.setState(State::MainMenu);
    }

    if(getBtn1() || getBtn2()){ 
        resetInactivity();
    }

    // poll the RTC once per second
    if(millis() - clockReadTimer_ms > 1000){
        clockReadTimer_ms = millis();
        globalState.currentTime = _clock.Read();
    }

    // handle manual shut down
    if (getBtn2HeldMS() >= 3000 && shuttingDown == false) {

        // Note:
        // The LTC2954 is configured to cut power after the button is held down for 6 seconds.
        // So we are effectivelly limited to 6 seconds to close up shop and shut down gracefully
        // before the LTC2954 activates its failsafe.

        globalState.currentHeader.shutDownReason = ShutDownReason::PowerOff;
        eeprom.UpdateStatusHeader(globalState.currentHeader);

        logl("shutting down...");

        shuttingDown = true;
        shutdownTimer = millis() - 3000;
        app.setState(State::ShutDownScreen);
    }

    if (shuttingDown && millis() - shutdownTimer >= 4000) {
        _display.FullClear();
        _display.ShutDown();

        if(power::USBConnected()){
            Serial.printf("powered down - %d\n", (int)(millis() - shutdownTimer));
            delay(100);
        }
        power::ShutdownSystem();

        // shouldn't ever get to this point unless powered by USB and a mistake was made. Shutting down isn't allowed while plugged in.
        while (shutdownTimer < 6500 && getPinLevel(pins::powerBtn) == true) {
            delay(1);
        }

        // That didn't work. I guess we'll just hibernate and pretend to be asleep? At least that way it will require a button press to turn back on
        shuttingDown = false;
        power::HibernateSystem();
    }

    // handle RTC alarm while already awake
    if (_clock.CheckAlarm()) {
        logl("alarm triggered");
        _clock.ClearAlarm1();

        for (int i = 0; i < 5; i++)
        {
            // idk why, but sometimes it takes more than one try to get valid data from the SHT45
            if(globalState.lastClimateReading.humidity_raw != 0.0f)
                break;  
            getClimate(globalState.lastClimateReading); 
        }

        eeprom.AddClimateSample(globalState.currentHeader, globalState.lastClimateReading);
 
        // there is a chance the battery has reached critical levels due to the user keeping the device away for a long time. Normally this 
        // is checked on device wake-up, but we should still check the battery at least once per minute when it is kept awake like this.

        if(power::USBConnected() == false){

            PowerStatus ps;
            power::GetPowerStatus(ps);

            if(ps.batteryVoltage_mv <= Constants::lowBatteryThreshold_mv){
                handleDeadBattery(false, false);
                // unreachable code
            }
        }

        if(app.getState() == State::StandardDisplay){
            app.setState(State::StandardDisplay); // refresh screen to reflect new time and temperature
        }
        else if(app.getState() == State::ChargingScreen){
            app.setState(State::ChargingScreen); // trigger periodic battery value check/update
        }
    }

    if(usbConnected){
        pollUSB();

        if(power::ChargeStatus() && !chargingScreenDismissed)
        {
            if(downloadingFirmware == false && LoggerEnabled == false){
                if(app.getState() != State::ChargingScreen && 
                app.getState() != State::InvalidStateNotice &&
                app.getState() != State::UpdateComplete){
                    app.setState(State::ChargingScreen);
                    globalState.currentHeader.displayingNightMode = false;
                }
            }
        }
    }
    else if(app.getState() == State::ChargingScreen)
    {
        // stop showing charging screen immedidately when unplugged
        resetInactivity();
        _display.EnableFullRefresh();
        app.setState(State::StandardDisplay);
    }


    // deep sleep due to inactivity
    if(
        !usbConnected && !shuttingDown &&
        (millis() - deepSleepInactivityTimer_ms > GetDeepSleepInactivityThreshold_ms() || globalState.shouldGoToSleep))
    {
        _display.EnableFullRefresh();
        globalState.sleepIndicator = true;

        // bool displayColdNow = globalState.lastClimateReading.Temperature_c() < Constants::lowTemperatureDisplayThreshold_C;
        // if(!displayColdNow && globalState.currentSettings.nightScreen && isNightHours(globalState.currentTime)){
        //     // re-enter night mode when sleeping due to inactivity during night hours
        //     app.setState(State::NightMode);
        //     globalState.currentHeader.displayNightMode = true;
        // } else {
        //     globalState.currentHeader.displayNightMode = false;
        //     app.setState(State::StandardDisplay);
        // }

        app.setState(State::StandardDisplay);
        app.handle(globalState);
        preHibernateTasks();
        power::HibernateSystem();

        // unreachable code due to deep sleep
    }

    // light sleep due to inactivity
    if(!shuttingDown && millis() - lightSleepInactivityTimer_ms > GetLightSleepInactivityThreshold_ms()){
        _display.Hibernate();
        if(!usbConnected)
            doLightSleep();
    }

    State stateBeforeHandle = app.getState();
    app.handle(globalState);
    if(stateBeforeHandle == State::ChargingScreen && app.getState() != State::ChargingScreen)
        chargingScreenDismissed = true;

    firstLoop = false;
}
