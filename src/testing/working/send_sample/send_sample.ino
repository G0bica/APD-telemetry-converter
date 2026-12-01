/*
  FrSky S.Port sensor test: answers the receiver's poll with a sample byte.
  DEBUG VERSION - prints what comes in from the receiver over USB serial (115200).

  The value is sent as temperature sensor T1 (app ID 0x0400). It starts at 35
  and goes up by 1 after every reply, so on the radio Tmp1 counts 35, 36, 37 ...
  (about 4 per second, wrapping back to 0 after 255). If it keeps counting
  smoothly, every reply is arriving; jumps or a frozen number mean lost replies.

  S.Port: 57600 baud, 8N1, INVERTED, half-duplex on ONE wire.
  The receiver sends 0x7E + <physical ID> about every 12 ms, cycling through all IDs.
  When it polls our ID we answer with one 8-byte data frame:
      0x10 | appId (2 bytes, LSB first) | value (4 bytes, LSB first) | CRC

  Wiring (Uno):
      S.Port signal --[1 kΩ]-- D3
      S.Port GND ------------- GND
      (S.Port + is the receiver's supply; power the Uno from USB while testing)

  Debug output (Serial Monitor at 115200):
    - at startup: the config, whether SENSOR_ID is a valid physical ID, and the exact
      frame bytes that will be sent
    - DEBUG_RAW:   every byte received, in hex, one line per poll ("7E E9 ...");
                   "<- REPLY" marks where we answered
    - DEBUG_STATS: a summary every STATS_MS: byte counts, which IDs the receiver
                   polls, which IDs other sensors already answer, our replies

  The raw dump never blocks: if the USB serial buffer is full, characters are
  dropped (and counted) instead of delaying the reply. The stats block does
  block for a few ms, so a reply or two may be missed around each summary.
*/
#include <SoftwareSerial.h>

#define SPORT_PIN   4         // one pin for both RX and TX
#define SENSOR_ID   0x98      // must be one of PHYS_IDS below (the startup check tells you)
#define APP_ID      0x0400    // T1 temperature, value in °C

// ---- debug settings ----
#define DEBUG_RAW    0        // 1 = hex dump of every received byte
#define DEBUG_STATS  0        // 1 = periodic summary
#define STATS_MS     2000     // summary interval

uint8_t sampleByte = 0x23;    // the value to send: starts at 35, +1 after every reply

// Wait this long after the poll before answering. Replying instantly is too early:
// the receiver is still finishing its own byte and hasn't switched to listening.
// Too late and the reply runs into the next poll. Try 300-3000 if 1000 doesn't work.
#define REPLY_DELAY_US 1000

SoftwareSerial sport(SPORT_PIN, SPORT_PIN, true);   // RX, TX, inverted logic

// The 28 valid S.Port physical IDs (the ID number with check bits on top).
// Index 0 = physical ID 1 in OpenTX/EdgeTX numbering, index 27 = ID 28.
const uint8_t PHYS_IDS[28] = {
  0x00, 0xA1, 0x22, 0x83, 0xE4, 0x45, 0xC6, 0x67,
  0x48, 0xE9, 0x6A, 0xCB, 0xAC, 0x0D, 0x8E, 0x2F,
  0xD0, 0x71, 0xF2, 0x53, 0x34, 0x95, 0x16, 0xB7,
  0x98, 0x39, 0xBA, 0x1B
};

// ---- debug state ----
uint32_t rxBytes      = 0;    // all bytes received
uint32_t startBytes   = 0;    // 0x7E bytes (= polls)
uint32_t invalidIds   = 0;    // byte after 0x7E that isn't a valid physical ID
uint32_t ourPolls     = 0;    // times the receiver polled SENSOR_ID
uint32_t replies      = 0;    // frames we sent
uint32_t swOverflows  = 0;    // SoftwareSerial RX buffer overflows (we read too slowly)
uint32_t dbgDropped   = 0;    // raw-dump chars dropped because USB serial was busy
uint32_t lastRxBytes  = 0;    // for "bytes since last summary"
uint16_t pollsPerId[28];      // how often each physical ID was polled
uint32_t answeredMask = 0;    // bit i = another sensor answered PHYS_IDS[i]
uint8_t  lastInvalid  = 0;    // last invalid ID byte seen

uint8_t  lastTx[16];          // bytes of our last reply, as they went on the wire
uint8_t  lastTxLen = 0;

int8_t physIndex(uint8_t b) {
  for (uint8_t i = 0; i < 28; i++) if (PHYS_IDS[i] == b) return i;
  return -1;
}

// ---- debug print helpers ----
// Non-blocking: only writes if there is room in the USB serial TX buffer.
void dbgWrite(const char *s) {
  size_t n = strlen(s);
  if ((size_t)Serial.availableForWrite() >= n) Serial.print(s);
  else dbgDropped += n;
}

void dbgHex(uint8_t b) {
  const char hex[] = "0123456789ABCDEF";
  char s[4] = { hex[b >> 4], hex[b & 0x0F], ' ', 0 };
  dbgWrite(s);
}

// Blocking hex print, used only in startup and summary output.
void printHex2(uint8_t b) {
  if (b < 0x10) Serial.print('0');
  Serial.print(b, HEX);
}

// ---- S.Port ----

// Build the 8 raw bytes of a data frame (before byte stuffing).
void buildFrame(uint16_t appId, uint32_t value, uint8_t f[8]) {
  f[0] = 0x10;                                       // data frame
  f[1] = (uint8_t)appId;  f[2] = (uint8_t)(appId >> 8);   // app ID, LSB first
  f[3] = (uint8_t)value;  f[4] = (uint8_t)(value >> 8);   // value, LSB first
  f[5] = (uint8_t)(value >> 16); f[6] = (uint8_t)(value >> 24);

  // CRC: sum of the 7 bytes with the carry folded back in, then 0xFF - sum
  uint16_t crc = 0;
  for (uint8_t i = 0; i < 7; i++) {
    crc += f[i];
    crc += crc >> 8;
    crc &= 0xFF;
  }
  f[7] = 0xFF - crc;
}

void txByte(uint8_t b) {
  sport.write(b);
  if (lastTxLen < sizeof(lastTx)) lastTx[lastTxLen++] = b;
}

// S.Port byte stuffing: 0x7E and 0x7D inside a frame are sent as 0x7D, byte ^ 0x20
void writeStuffed(uint8_t b) {
  if (b == 0x7E || b == 0x7D) {
    txByte(0x7D);
    txByte(b ^ 0x20);
  } else {
    txByte(b);
  }
}

void sendFrame(uint16_t appId, uint32_t value) {
  uint8_t f[8];
  buildFrame(appId, value, f);

  lastTxLen = 0;
  sport.stopListening();          // don't receive our own transmission
  pinMode(SPORT_PIN, OUTPUT);     // take the line
  for (uint8_t i = 0; i < 8; i++) writeStuffed(f[i]);
  pinMode(SPORT_PIN, INPUT);      // release the line so the receiver can talk again
  sport.listen();
  replies++;
}

// ---- startup report ----
void printStartup() {
  Serial.println();
  Serial.println(F("=== S.Port sensor DEBUG ==="));
  Serial.print(F("Pin D")); Serial.print(SPORT_PIN);
  Serial.println(F(", 57600 baud, inverted"));

  Serial.print(F("SENSOR_ID 0x")); printHex2(SENSOR_ID);
  int8_t idx = physIndex(SENSOR_ID);
  if (idx >= 0) {
    Serial.print(F(" = physical ID ")); Serial.print(idx + 1);
    Serial.println(F(" (valid)"));
  } else {
    Serial.println(F("  !! NOT a valid physical ID - the receiver will never poll it."));
    Serial.println(F("     Pick one from the 'IDs polled' list below that nobody answers."));
  }

  Serial.print(F("APP_ID 0x")); Serial.print(APP_ID, HEX);
  Serial.print(F(", value ")); Serial.print(sampleByte);
  Serial.print(F(" (0x")); printHex2(sampleByte); Serial.println(')');

  uint8_t f[8];
  buildFrame(APP_ID, sampleByte, f);
  Serial.print(F("Reply frame (before stuffing): "));
  for (uint8_t i = 0; i < 8; i++) { printHex2(f[i]); Serial.print(' '); }
  Serial.println();
  Serial.println(F("Listening..."));
}

// ---- periodic summary ----
void printStats() {
  uint32_t delta = rxBytes - lastRxBytes;
  lastRxBytes = rxBytes;

  Serial.println();
  Serial.println(F("--- stats ---"));
  Serial.print(F("rx bytes: ")); Serial.print(rxBytes);
  Serial.print(F(" (+")); Serial.print(delta); Serial.print(F(")"));
  Serial.print(F("  polls: ")); Serial.print(startBytes);
  Serial.print(F("  invalid IDs: ")); Serial.print(invalidIds);
  if (invalidIds) { Serial.print(F(" (last 0x")); printHex2(lastInvalid); Serial.print(')'); }
  Serial.println();

  Serial.print(F("SoftSerial overflows: ")); Serial.print(swOverflows);
  Serial.print(F("  debug chars dropped: ")); Serial.println(dbgDropped);

  if (delta == 0) {
    Serial.println(F("!! Nothing received since last summary: check GND, the 1k resistor,"));
    Serial.println(F("   that the receiver is powered and bound, and the signal is on D3."));
  }

  Serial.print(F("our ID 0x")); printHex2(SENSOR_ID);
  Serial.print(F(": polled ")); Serial.print(ourPolls);
  Serial.print(F(", replied ")); Serial.println(replies);

  Serial.print(F("last reply on wire: "));
  if (lastTxLen == 0) Serial.print(F("(none yet)"));
  for (uint8_t i = 0; i < lastTxLen; i++) { printHex2(lastTx[i]); Serial.print(' '); }
  Serial.println();

  Serial.print(F("IDs polled (id:count): "));
  for (uint8_t i = 0; i < 28; i++) {
    if (!pollsPerId[i]) continue;
    printHex2(PHYS_IDS[i]); Serial.print(':'); Serial.print(pollsPerId[i]); Serial.print(' ');
  }
  Serial.println();

  Serial.print(F("IDs answered by other sensors (taken): "));
  if (!answeredMask) Serial.print(F("none"));
  for (uint8_t i = 0; i < 28; i++) {
    if (answeredMask & (1UL << i)) { printHex2(PHYS_IDS[i]); Serial.print(' '); }
  }
  Serial.println();
  Serial.println(F("-------------"));
}

void setup() {
  sport.begin(57600);
  pinMode(SPORT_PIN, INPUT);      // listen by default, never drive the line idle
  Serial.begin(115200);           // USB debug
  printStartup();
}

void loop() {
  // 0 = waiting for 0x7E, 1 = got 0x7E (next byte is the polled ID),
  // 2 = got an ID that isn't ours (a following non-0x7E byte means another sensor answered)
  static uint8_t state = 0;
  static int8_t  polledIdx = -1;
  static uint32_t lastStats = 0;

  if (sport.overflow()) swOverflows++;

  while (sport.available()) {
    uint8_t b = sport.read();
    rxBytes++;

#if DEBUG_RAW
    if (b == 0x7E) dbgWrite("\r\n");   // one line per poll
    dbgHex(b);
#endif

    if (b == 0x7E) {
      startBytes++;
      state = 1;
      continue;
    }

    if (state == 1) {
      polledIdx = physIndex(b);
      if (polledIdx >= 0) pollsPerId[polledIdx]++;
      else { invalidIds++; lastInvalid = b; }

      // Answer only if the poll is fresh: if more bytes are already waiting
      // behind it, we are late and a reply now would collide with other traffic.
      if (b == SENSOR_ID && !sport.available()) {
        ourPolls++;
        delayMicroseconds(REPLY_DELAY_US);   // let the receiver finish and turn around
        if (!sport.available()) {            // still our slot? (no new poll arrived meanwhile)
          sendFrame(APP_ID, sampleByte);
          sampleByte++;                      // next reply sends the next number (255 wraps to 0)
        }
#if DEBUG_RAW
        dbgWrite("<- REPLY ");
#endif
        state = 0;
      } else {
        state = 2;
      }
      continue;
    }

    if (state == 2) {
      // a byte after someone else's poll = that sensor answered, so its ID is taken
      if (polledIdx >= 0) answeredMask |= (1UL << polledIdx);
      state = 0;
    }
  }

#if DEBUG_STATS
  if (millis() - lastStats >= STATS_MS) {
    lastStats = millis();
    printStats();
  }
#endif
}
