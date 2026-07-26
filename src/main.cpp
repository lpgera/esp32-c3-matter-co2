#include <Arduino.h>
#include <Matter.h>
#include <Preferences.h>

#define LED_PIN 8

static MatterDimmableLight matterLight;
static Preferences matterPref;
static auto onOffPrefKey = "OnOff";
static auto brightnessPrefKey = "Brightness";

static uint32_t button_time_stamp = 0;
static bool button_state = false;

static bool onLightChange(bool state, uint8_t brightness) {
    Serial.printf("Light change: %d %d \n", state, brightness);
    if (state) {
        digitalWrite(LED_PIN, LOW);
    } else {
        digitalWrite(LED_PIN, HIGH);
    }
    matterPref.putUChar(brightnessPrefKey, brightness);
    matterPref.putBool(onOffPrefKey, state);
    return true;
}

void setup() {
    pinMode(BOOT_PIN, INPUT_PULLUP);
    pinMode(LED_PIN, OUTPUT);
    Serial.begin(115200);
    matterPref.begin("MatterPrefs", false);
    bool lastOnOffState = matterPref.getBool(onOffPrefKey, true);
    uint8_t lastBrightness = matterPref.getUChar(brightnessPrefKey, 15);
    matterLight.begin(lastOnOffState, lastBrightness);
    matterLight.onChange(onLightChange);\
    ArduinoMatter::begin();
    if (!ArduinoMatter::isDeviceCommissioned()) {
        Serial.println("Device is not commissioned. Waiting for setup...");
        Serial.print("Manual pairing code: ");
        Serial.println(ArduinoMatter::getManualPairingCode());
        Serial.print("QR code URL: ");
        Serial.println(ArduinoMatter::getOnboardingQRCodeUrl());
    } else {
        Serial.println("Device is already commissioned.");
        matterLight.updateAccessory();
    }
}

void loop() {
    if (digitalRead(BOOT_PIN) == LOW && !button_state) {
        button_time_stamp = millis();
        button_state = true;
    }
    const uint32_t time_diff = millis() - button_time_stamp;
    if (digitalRead(BOOT_PIN) == HIGH && button_state && time_diff > 250) {
        Serial.println("User button released. Toggling Light!");
        matterLight.toggle();
        button_state = false;
    }
    if (button_state && time_diff > 5000) {
        Serial.println("Decommissioning the Light Matter Accessory. It shall be commissioned again.");
        matterLight = false;
        ArduinoMatter::decommission();
        button_time_stamp = millis();
    }
}