# Matter CO2 sensor

## Components

ESP32-C3

Senseair S8 CO2 sensor

## Wiring

| Senseair S8 Pin | ESP32-C3 Pin | Notes |
| :--- | :--- | :--- |
| **G0** | **GND** | Common ground |
| **G+** | **5V / VBUS** | Requires 4.5 - 5.25V. Do NOT use 3.3V to power the sensor. |
| **TXD** | **RX (e.g., GPIO 4)** | Connects to an ESP32-C3 RX pin |
| **RXD** | **TX (e.g., GPIO 5)** | Connects to an ESP32-C3 TX pin |
