/*
  ============================================================================
  ESC telemetry -> FrSky S.Port
  ============================================================================

  WHAT IT DOES (one cycle, repeated forever)
    1. WAIT_ESC : read one 10-byte telemetry packet from the ESC and decode it.
    2. SENDING  : every time the receiver polls our ID, send ONE value:
                    poll 1 -> temperature   (Tmp1)
                    poll 2 -> voltage       (VFAS)
                    poll 3 -> current       (Curr)
                    poll 4 -> consumption   (DIY 0x5100, raw mAh)
                    poll 5 -> eRPM          (RPM)
                  After the 5th value it goes back to step 1 for a fresh ESC packet.

    While waiting for the ESC (step 1) we still READ the S.Port line, so we always
    know where a poll starts, but we don't answer. If the ESC sends packets slowly,
    the radio may say "sensor lost" in that gap (see DEBUG output: ESC packets/s).

  ESC PACKET (10 bytes, KISS / BLHeli_32 style, multi-byte values high byte first)
      byte 0     temperature   °C
      byte 1-2   voltage       0.01 V
      byte 3-4   current       0.01 A
      byte 5-6   consumption   mAh
      byte 7-8   eRPM / 100
      byte 9     CRC8 over bytes 0-8

  S.PORT FRAME WE SEND (8 bytes, multi-byte values LOW byte first)
      0x10 | app ID (2) | value (4) | CRC

  WIRING
    NodeMCU (ESP8266):  ESC telemetry -> RX (GPIO3)   (unplug while uploading!)
                        S.Port signal --[1 kΩ]-- D2 (GPIO4)
    Uno:                ESC telemetry -> D0 (RX)      (unplug while uploading!)
                        S.Port signal --[1 kΩ]-- D4
    All grounds (ESC, receiver, board) connected together.
*/

#include <SoftwareSerial.h>

// ------------------------------------------------------------------ settings --

#define SPORT_PIN   4         // ESP8266: GPIO4 = board label D2.  Uno: D4.
#define SENSOR_ID   0x98      // our S.Port physical ID (shows on Ethos as "18")

// S.Port app IDs: what each value means to the radio
#define TEMP_ID         0x0400   // Tmp1, 1 °C
#define VOLTAGE_ID      0x0210   // VFAS, 0.01 V
#define CURRENT_ID      0x0200   // Curr, 0.1 A
#define CONSUMPTION_ID  0x5100   // DIY range, raw number (name it "mAh" on the radio)
#define RPM_ID          0x0500   // RPM
#define POLE_PAIRS  7

// Wait this long after our poll before answering (instantly is too early).
// These are the values that worked in your tests on each board.
#if defined(ESP8266)
  #define REPLY_DELAY_US 2000
#else
  #define REPLY_DELAY_US 1000
#endif

#define CHECK_ESC_CRC  0      // 1 = drop ESC packets with a wrong CRC8 (set 0 if your ESC has none)
#define ESC_GAP_US     2000   // silence this long on the ESC line = a new packet starts
#define DEBUG          0      // 1 = print a status line over USB once a second

SoftwareSerial sport(SPORT_PIN, SPORT_PIN, true);   // one wire for RX and TX, inverted

// ------------------------------------------------------------------- state --

enum Mode { WAIT_ESC, SENDING };
Mode mode = WAIT_ESC;

struct Telemetry {            // decoded ESC values, already in S.Port units
  uint32_t tempC;             // °C
  uint32_t volts;             // 0.01 V
  uint32_t amps;              // 0.1 A
  uint32_t mAh;               // mAh
  uint32_t rpm;               // eRPM
};
Telemetry telem;

uint8_t  escBuf[10];          // ESC packet being collected
uint8_t  escLen = 0;          // bytes collected so far
uint32_t lastEscByteUs = 0;   // when the last ESC byte was read

uint8_t  nextValue = 0;       // which of the 5 values the next poll gets (0..4)

// debug counters
uint32_t escPackets = 0, escCrcErrors = 0, ourPolls = 0, replies = 0;


// =========================================================== ESC side =======

// CRC8 used by KISS / BLHeli_32 telemetry (polynomial 0x07)
uint8_t crc8(const uint8_t *buf, uint8_t len) {
  uint8_t crc = 0;
  for (uint8_t i = 0; i < len; i++) {
    crc ^= buf[i];
    for (uint8_t b = 0; b < 8; b++)
      crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x07) : (uint8_t)(crc << 1);
  }
  return crc;
}

// Turn the 10 ESC bytes into S.Port values.
void decode(const uint8_t *buf, Telemetry *t) {
  t->tempC = buf[0];
  t->volts = (uint16_t)((buf[1] << 8) | buf[2]);                   // 0.01 V, as VFAS wants
  t->amps  = (uint16_t)((buf[3] << 8) | buf[4]) / 10;              // 0.01 A -> 0.1 A for Curr
  t->mAh   = (uint16_t)((buf[5] << 8) | buf[6]);
  t->rpm   = (uint32_t)(uint16_t)((buf[7] << 8) | buf[8]) * 100;   // eRPM/100 -> eRPM
}

// Collect ESC bytes without ever waiting. Returns true when a good packet is decoded.
// A gap of ESC_GAP_US with no bytes means the next byte is the start of a packet,
// so we never start reading in the middle of one.
bool readEsc() {
  while (Serial.available()) {
    uint8_t c = Serial.read();
    uint32_t now = micros();
    if (now - lastEscByteUs > ESC_GAP_US) escLen = 0;   // gap -> new packet
    lastEscByteUs = now;

    if (escLen < 10) escBuf[escLen++] = c;
    if (escLen == 10) {
      escLen = 0;
#if CHECK_ESC_CRC
      if (crc8(escBuf, 9) != escBuf[9]) { escCrcErrors++; continue; }
#endif
      decode(escBuf, &telem);
      escPackets++;
      return true;
    }
  }
  return false;
}

// Throw away ESC bytes that piled up while we were sending, so the next packet
// we decode is a fresh one.
void flushEsc() {
  while (Serial.available()) Serial.read();
  escLen = 0;
  lastEscByteUs = micros();
}


// ======================================================== S.Port side =======

// Send one byte; 0x7E and 0x7D inside a frame go as 0x7D, byte ^ 0x20.
void sendByte(uint8_t b) {
  if (b == 0x7E || b == 0x7D) { sport.write(0x7D); sport.write(b ^ 0x20); }
  else                        { sport.write(b); }
}

void sendFrame(uint16_t appId, uint32_t value) {
  uint8_t f[7] = {
    0x10,                                         // data frame
    (uint8_t)appId, (uint8_t)(appId >> 8),        // app ID, low byte first
    (uint8_t)value, (uint8_t)(value >> 8),        // value, low byte first
    (uint8_t)(value >> 16), (uint8_t)(value >> 24)
  };
  // CRC: add the 7 bytes, folding the carry back in, then 0xFF - sum
  uint16_t sum = 0;
  for (uint8_t i = 0; i < 7; i++) { sum += f[i]; sum += sum >> 8; sum &= 0xFF; }

  // take the wire, send, give it back
#if defined(ESP8266)
  sport.enableTx(true);
#else
  sport.stopListening();
  pinMode(SPORT_PIN, OUTPUT);
#endif
  for (uint8_t i = 0; i < 7; i++) sendByte(f[i]);
  sendByte(0xFF - sum);
#if defined(ESP8266)
  sport.enableTx(false);
#else
  pinMode(SPORT_PIN, INPUT);
  sport.listen();
#endif
  replies++;
}

// Send value number i (0..4).
void sendValue(uint8_t i) {
  switch (i) {
    case 0: sendFrame(TEMP_ID,        telem.tempC); break;
    case 1: sendFrame(VOLTAGE_ID,     telem.volts); break;
    case 2: sendFrame(CURRENT_ID,     telem.amps);  break;
    case 3: sendFrame(CONSUMPTION_ID, telem.mAh);   break;
    case 4: sendFrame(RPM_ID,         telem.rpm);   break;
  }
}

// Watch the S.Port line for polls. In SENDING mode, answer each poll for our ID
// with the next value; after the 5th, switch back to WAIT_ESC.
// In WAIT_ESC mode the bytes are read (so we stay in step) but not answered.
void transmit() {
  static bool lastWasStart = false;     // previous byte was 0x7E (start of a poll)

  while (sport.available()) {
    uint8_t b = sport.read();

    // Our poll = 0x7E followed by SENSOR_ID. Only answer if it's fresh
    // (nothing queued behind it), otherwise we'd reply late and collide.
    if (lastWasStart && b == SENSOR_ID && !sport.available()) {
      ourPolls++;
      if (mode == SENDING) {
        delayMicroseconds(REPLY_DELAY_US);          // let the receiver turn around
        if (!sport.available()) {                   // still our slot?
          sendValue(nextValue);
          nextValue++;
          if (nextValue >= 5) {                     // all 5 sent:
            nextValue = 0;
            mode = WAIT_ESC;                        //   go get a fresh ESC packet
            flushEsc();
          }
        }
      }
    }
    lastWasStart = (b == 0x7E);
  }
}


// ============================================================== main ========

void setup() {
  Serial.begin(115200, SERIAL_8N1);   // ESC telemetry in on RX; debug out on TX
  sport.begin(57600);
#if defined(ESP8266)
  sport.enableTx(false);              // start as listener
#else
  pinMode(SPORT_PIN, INPUT);
#endif
  flushEsc();
}

void loop() {
  // Step 1: waiting for the ESC. As soon as a good packet is decoded, start sending.
  if (mode == WAIT_ESC && readEsc()) {
    nextValue = 0;
    mode = SENDING;
  }

  // Step 2 (and keeping in step during step 1): handle S.Port polls.
  transmit();

#if DEBUG
  // Once a second:
  //   ESC packets stays 0, CRC errors climb -> wrong packet format: try CHECK_ESC_CRC 0
  //   ESC packets and CRC errors both 0     -> no ESC data on RX (wiring / ESC not sending)
  //   polls for us 0                        -> S.Port line not read (pin / wiring)
  static uint32_t lastPrint = 0;
  if (millis() - lastPrint >= 1000) {
    lastPrint = millis();
    Serial.print("ESC packets: ");   Serial.print(escPackets);
    Serial.print("  CRC errors: ");  Serial.print(escCrcErrors);
    Serial.print("  polls for us: "); Serial.print(ourPolls);
    Serial.print("  replies: ");     Serial.print(replies);
    Serial.print("  T/V/A/mAh/RPM: ");
    Serial.print(telem.tempC); Serial.print('/');
    Serial.print(telem.volts); Serial.print('/');
    Serial.print(telem.amps);  Serial.print('/');
    Serial.print(telem.mAh);   Serial.print('/');
    Serial.println(telem.rpm);
  }
#endif
}
