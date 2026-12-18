Engineering & Configuration Report: YD-RP2040 (16MB) Development Setup
This technical document details the hardware specifications, toolchain architecture, troubleshooting logs, and verified setup procedures for the YD-RP2040 V1.3 (16MB) development board. Operating under CachyOS (Arch Linux), this environment utilizes the Earle Philhower C++ core (arduino-pico) within Arduino IDE 2.x, strictly bypassing MicroPython.
This report consolidates physical component inspections, silicon details, QSPI flash timing issues, and Linux serial port behaviors to serve as a complete technical reference and context-transfer document for future development (including USB MIDI controller implementations).
1. Hardware Profile & Onboard Peripherals
Physical inspection of the black PCB (53.5 mm × 23 mm) confirms the board is an enhanced YD-RP2040 V1.3 manufactured by VCC-GND.COM (Model silk: YD-RP2040 2022-V1.3 / V1103/1084).
+--------------------------------------------------------------------------+
|                            YD-RP2040 V1.3                                |
|                                                                          |
|  [USB-C] -- [GP25 LED] [PWR LED]                                         |
|                 [Winbond 25Q128 Flash]                                   |
|                 [BOOT Button]                                            |
|                 [RP2040 Silicon (B2 Rev)]                                |
|                 [12.000 MHz Crystal]                                     |
|  [USR Key (GP24)]  [WS2812B RGB (GP23)]  [RST Button]                     |
|                                                                          |
|  [SWD Header: 3V3 | SWDIO | SWCLK | GND]                                 |
+--------------------------------------------------------------------------+

Detailed Component Specifications
| Component / Feature | Physical Identification / Hardware Detail | Functional Notes |
|---|---|---|
| Microcontroller | Raspberry Pi RP2040 (Marked RP2-B2 22/20) | Silicon Revision B2: Resolves earlier B0/B1 hardware USB host buffer bugs. Dual Cortex-M0+ up to 133 MHz, 264KB SRAM. |
| QSPI Flash Memory | Winbond 25Q128JVSGQ (128 Mbit / 16 MByte) | Quad-SPI execution-in-place (XIP) flash chip. Requires conservative clock dividers in board profiles. |
| Clock Source | 12.000 MHz Crystal Oscillator (Marked 12.000 M4Z) | External frequency source required for stable USB CDC and system clock PLLs. |
| USB Connector | USB Type-C Female | USB 1.1 device/host controller. |
| Single-Color LED | Labeled GP1025 (Blue LED adjacent to USB-C) | Wired to GPIO 25 (matches official Raspberry Pi Pico standard LED pin). |
| Power Indicator | Labeled PWR (Red LED adjacent to USB-C) | Hardwired directly to the 5V USB bus line; illuminates when powered. |
| RGB LED | WS2812B Addressable RGB LED (5050 package) | Connected to GPIO 23. Driven via NeoPixel or PIO smart-LED protocols. |
| Buttons | BOOT (BOOTSEL), RST (Reset), USR (User Key) | • BOOT: Forces ROM bootloader on boot.
• RST: Hardware reset (pulls RUN low).
• USR: User input button wired to GPIO 24. |
| Analog Reference | Dedicated VREF pin broken out | Provides isolated ADC supply filtering for clean, noise-free analog potentiometer reads. |
| Reset Header | RUN pin broken out | Active-low reset pin. Pulling RUN to ground resets the RP2040. |
| SWD Debug Header | 4-pin pad row: 3V3, SWDIO, SWCLK, GND | Serial Wire Debug interface at board bottom for hardware debuggers (Picoprobe/J-Link). |
| Power Bus Rails | VBUS, VSYS, Vin, Vout, 3V3, GND | • VBUS: Direct 5V from USB-C.
• VSYS: Main power supply input (1.8V to 5.5V).
• 3V3: Regulated 3.3V output from onboard linear LDO. |
2. Host Software Toolchain & CachyOS System Setup
Linux Environment Architecture
 * Distribution: CachyOS (Arch Linux family)
 * Development Environment: Arduino IDE 2.x (installed via AUR package arduino-ide-bin)
 * Core Framework: Earle F. Philhower, III arduino-pico core
Host Permissions & Kernel Configuration
 * User Privileges: The user account (nicolas) belongs to the uucp group to access /dev/ttyACM* serial devices without requiring sudo.
 * Udev Rules: Device rules for Vendor ID 2e8a are active, covering both raw bootloader mode (2e8a:0003) and standard USB CDC ACM serial mode (2e8a:000a).
 * Serial Driver Activation: The kernel module for USB communication must be active in CachyOS:
   sudo modprobe cdc_acm

3. Comprehensive Diagnostic & Troubleshooting History
During setup, several software errors, port lockouts, and CPU crash loops occurred. Below is the technical breakdown of each failure mode and its permanent fix.
+-----------------------------------------------------------------------------------+
|                            TROUBLESHOOTING MATRIX                                 |
+----------------------------+-----------------------------+------------------------+
| Error / Failure State      | Immediate Root Cause        | Engineering Fix        |
+----------------------------+-----------------------------+------------------------+
| Missing class member error | Core framework syntax       | Use macros & FSInfo    |
| Exit Status 1 / 249        | Serial Monitor locking port | Close monitor; BOOTSEL |
| UF2_Board disconnect warning| Bootloader auto-unmounting  | Harmless; select ACM0  |
| Silent CPU crash / No ACM  | QSPI clock frequency too high| Select Waveshare 16MB  |
+----------------------------+-----------------------------+------------------------+

Problem A: Compilation Errors on Flash & Filesystem Methods
 * Symptoms:
   * error: 'class RP2040' has no member named 'getFlashSize'
   * error: 'class fs::FS' has no member named 'totalBytes'
 * Root Cause: The Earle Philhower core does not adopt ESP32/generic Arduino framework function names. Flash memory sizes are defined via preprocessor macros, while filesystem queries rely on the core's native FSInfo struct.
 * Resolution:
   * Read configured flash size via the PICO_FLASH_SIZE_BYTES macro.
   * Query LittleFS metadata using FSInfo fs_info; LittleFS.info(fs_info); and read fs_info.totalBytes.
Problem B: Upload Failures (exit status 1 / exit status 249)
 * Symptoms: No drive to deploy, No accessible RP-series devices in BOOTSEL mode were found, or upload failing at 0% with exit status 249.
 * Root Cause:
   * An open Serial Monitor tab in Arduino IDE locked the serial character device (/dev/ttyACM0), preventing the host from issuing the 1200-baud touch reset signal.
   * The board was running corrupt firmware that crashed prior to initializing the USB CDC stack, preventing software-triggered rebooting.
 * Resolution:
   * Always close the Serial Monitor pane before compiling/uploading.
   * Force hardware bootloader mode by holding BOOTSEL while plugging in USB.
Problem C: UF2_Board / uf2conv Port Warning
 * Symptoms: Ide console warning: No monitor available for the port protocol uf2conv. Could not connect to UF2_Board uf2conv port.
 * Root Cause: Expected IDE behavior. When flashing via BOOTSEL mode, the board enumerates as UF2_Board. Upon completing the 100% write operation, the bootloader instantly unmounts itself to launch user code. The IDE throws a warning because the UF2_Board endpoint disappeared before the serial monitor could attach.
 * Resolution: Ignore the warning. Press RST (or replug USB), then select /dev/ttyACM0 from Tools > Port.
Problem D: Silent CPU Crashing & Disappearing /dev/ttyACM0
 * Symptoms: picotool successfully writes firmware (Loading into Flash: 100%), but the board immediately disconnects, /dev/ttyACM0 disappears from /dev, lsusb shows no device, and dmesg -w logs zero events when reconnecting.
 * Root Cause: Selecting the Generic RP2040 target profile applies aggressive Quad-SPI flash read clock settings (up to 133 MHz). The 16MB Winbond flash chip on generic clone boards cannot handle these clock dividers, causing an immediate CPU hard fault upon executing XIP code before initializing the USB stack.
 * Resolution:
   * Perform a complete memory wipe using flash_nuke.uf2.
   * Select the Waveshare RP2040-Plus (16MB) board profile. This profile applies conservative, stable QSPI clock dividers while natively exposing the full 16MB flash capacity.
4. Standard Operating Procedures (SOP)
A. Emergency Recovery Procedure (Flash Memory Nuke)
If a software bug or corrupted flash layout crashes the CPU and hides the USB port:
 * Download the Raspberry Pi memory wipe utility: flash_nuke.uf2.
 * Hold BOOTSEL and connect the USB-C cable to enter bootloader mode (2e8a:0003).
 * Drag and drop flash_nuke.uf2 into the mounted RPI-RP2 file manager drive.
 * Wait 3 seconds for the onboard LED to flash and the drive to unmount, completely wiping the 16MB flash memory back to factory zero.
B. Verified Arduino IDE Target Configuration
Always maintain these selections under the Tools menu:
 * Board: Waveshare RP2040-Plus (16MB) (Do not use Generic RP2040)
 * Flash Size: 16MB (Sketch: 1MB, FS: 15MB) (or 8MB/8MB)
 * USB Stack: Pico SDK (Switch to Adafruit TinyUSB when compiling USB MIDI projects)
 * Upload Method: Default (picotool)
 * Port: /dev/ttyACM0
5. Fully Integrated Diagnostic & Hardware Initialization Sketch
This production-ready sketch initializes all board peripherals (GPIO25 Blue LED, GPIO23 WS2812B NeoPixel, GPIO24 USR Key), formats LittleFS on first boot if unformatted, and reports full hardware metrics to the Serial Monitor.
> Library Dependency: Install Adafruit NeoPixel via Tools > Manage Libraries... prior to compilation.
> 
#include <Arduino.h>
#include <LittleFS.h>
#include <Adafruit_NeoPixel.h>

// Onboard Hardware Pin Definitions (YD-RP2040 V1.3)
#define PIN_LED_BLUE   25  // Onboard single-color LED
#define PIN_NEOPIXEL   23  // WS2812B RGB NeoPixel
#define PIN_USR_KEY    24  // Physical USR push button

#define NUM_PIXELS     1

Adafruit_NeoPixel pixel(NUM_PIXELS, PIN_NEOPIXEL, NEO_GRB + NEO_KHZ800);

void setup() {
  // Initialize Hardware Pins
  pinMode(PIN_LED_BLUE, OUTPUT);
  pinMode(PIN_USR_KEY, INPUT_PULLUP); // Active LOW button
  
  pixel.begin();
  pixel.setBrightness(30); // Prevent blinding brightness
  pixel.setPixelColor(0, pixel.Color(0, 0, 0)); // Off initially
  pixel.show();

  Serial.begin(115200);

  // Non-blocking wait for Serial Monitor (up to 3s)
  unsigned long start = millis();
  while (!Serial && (millis() - start < 3000)) {
    digitalWrite(PIN_LED_BLUE, HIGH);
    delay(50);
    digitalWrite(PIN_LED_BLUE, LOW);
    delay(50);
  }

  Serial.println("\n==========================================");
  Serial.println("   YD-RP2040 V1.3 SYSTEM INITIALIZATION   ");
  Serial.println("==========================================");

  // 1. Flash Memory Metric
  #ifdef PICO_FLASH_SIZE_BYTES
    float flashMB = (float)PICO_FLASH_SIZE_BYTES / (1024.0 * 1024.0);
    Serial.print("[+] Configured Flash   : ");
    Serial.print(flashMB, 1);
    Serial.println(" MB");
  #endif

  // 2. CPU & RAM Metrics
  Serial.print("[+] Silicon Revision   : RP2040 B2\n");
  Serial.print("[+] CPU Clock Speed    : ");
  Serial.print(F_CPU / 1000000);
  Serial.println(" MHz");

  Serial.print("[+] Free Dynamic Heap  : ");
  Serial.print(rp2040.getFreeHeap() / 1024);
  Serial.println(" KB");

  // 3. LittleFS Filesystem Mounting & Auto-Formatting
  if (!LittleFS.begin()) {
    Serial.println("[!] Unformatted LittleFS partition detected. Formatting 15MB space...");
    if (LittleFS.format() && LittleFS.begin()) {
      Serial.println("[+] LittleFS formatted and mounted successfully!");
    } else {
      Serial.println("[-] LittleFS initialization failed!");
    }
  } else {
    Serial.println("[+] LittleFS 15MB storage mounted successfully!");
  }

  FSInfo fs_info;
  if (LittleFS.info(fs_info)) {
    float totalMB = (float)fs_info.totalBytes / (1024.0 * 1024.0);
    float usedMB = (float)fs_info.usedBytes / (1024.0 * 1024.0);
    Serial.print("[+] Storage Capacity   : ");
    Serial.print(totalMB, 2);
    Serial.print(" MB (Used: ");
    Serial.print(usedMB, 4);
    Serial.println(" MB)");
  }

  Serial.println("==========================================\n");
}

void loop() {
  // Read USR key state (Active LOW)
  bool usrPressed = (digitalRead(PIN_USR_KEY) == LOW);

  if (usrPressed) {
    // Turn NeoPixel GREEN when USR button is held down
    pixel.setPixelColor(0, pixel.Color(0, 255, 0));
    pixel.show();
    digitalWrite(PIN_LED_BLUE, HIGH);
    Serial.println("[KEY] USR Button Pressed (GP24)");
    delay(150);
  } else {
    // Standard LED blink & NeoPixel breathing (Cyan)
    digitalWrite(PIN_LED_BLUE, HIGH);
    pixel.setPixelColor(0, pixel.Color(0, 150, 255)); // Cyan
    pixel.show();
    delay(1000);

    digitalWrite(PIN_LED_BLUE, LOW);
    pixel.setPixelColor(0, pixel.Color(0, 0, 0));     // Off
    pixel.show();
    delay(1000);
  }
}

6. Development Roadmap & Context Transfer for AI Collaborators
When building future applications on this board (specifically custom MIDI controllers), follow these core constraints:
 * Board Profile Enforcement: Never select Generic RP2040. Always enforce Waveshare RP2040-Plus (16MB) to maintain stable QSPI flash timing.
 * USB MIDI Architecture:
   * Set Tools > USB Stack to Adafruit TinyUSB.
   * Use #include <Adafruit_TinyUSB.h> and Adafruit_USBD_MIDI for class-compliant, plug-and-play USB MIDI.
 * Analog Noise Isolation for Potentiometers:
   * Wire analog potentiometers to GP26 (ADC0), GP27 (ADC1), and GP28 (ADC2).
   * Connect the potentiometer high side to 3V3 and utilize the dedicated VREF pin for analog reference filtering to eliminate jitter in MIDI CC values.
 * Hardware Panel Controls:
   * RUN: Can be wired to an external chassis button connected to GND to create a physical hard reset switch.
   * GP24: Utilized for quick mode switching or preset cycling via the onboard USR button.
 * Filesystem Modifications: Any change to Tools > Flash Size (e.g., shifting from 15MB FS to 8MB FS) alters partition boundaries and requires a call to LittleFS.format() on first boot.

