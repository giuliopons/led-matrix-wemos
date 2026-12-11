/**
 * 2024-12-14
 * LED MATRIX + WEMOS
 * 
 * 
 * this version is unstable when the matrix is held vertically
 */

#include<Wire.h>

const int MPU = 0x68;  // I2C address of the MPU-6050

// Accelerometer zero offsets (raw units, 16384 = 1 g), subtracted from each
// reading. To measure them: call calibrateMPU() with the matrix lying flat;
// for Z subtract 16384 from the printed value.
#define ACCEL_OFFSET_X  1090
#define ACCEL_OFFSET_Y -1454
#define ACCEL_OFFSET_Z   -10

// Low-pass filter on the gravity direction: 0..1, lower = smoother but slower
#define ACCEL_SMOOTHING 0.3

// Dead zone on the gravity components (in g): this much is subtracted from
// each component, smaller values become 0. Sensor noise and tiny tilts then
// no longer push the pixels: without it, pixels on top of a pile kept
// rolling left and right with the matrix vertical, and wandered when flat.
#define GRAVITY_DEADZONE 0.1

bool mpuOk = false;    // MPU-6050 answered at startup

#include <Adafruit_GFX.h>
#include <Adafruit_NeoMatrix.h>
#include <Adafruit_NeoPixel.h>

#include "ap-wifi.h"

#define DATA_PIN D6
#define BTN_PIN D7
#define BTN_DEBOUNCE_MS 50   // the button must be stable this long to count

#define NUM_PIXELS 512

#define MATRIX_WIDTH 32
#define MATRIX_HEIGHT 16
#define DOTS 50


// Text frame time in ms (pause after each frame): higher = slower scroll.
// Used both with the portal closed and open.
#define TEXT_FRAME_MS 70

// Fixed text too long for one line: one word at a time, for this long (ms)
#define WORD_TIME_MS 2000

#define FRICTION 0.85          // velocity damping applied every frame
#define BORDER_FRICTION 0.5    // speed kept (reversed) after hitting a wall or a pixel
#define MIN_VELOCITY 1         // after a hit, slower components are set to 0

// Maximum speed of a liquid pixel, in cells per frame. Must stay <= 1: a
// faster pixel jumps over the cells in between and passes through others.
// Without this cap, v = (v + g) * FRICTION reaches ~5.7 cells/frame when the
// matrix is vertical (g ~ 1), which made the effect unstable.
#define MAX_SPEED 1.0

// Physics steps per frame. Each step moves a pixel at most MAX_SPEED cells
// with full collision checks, so pixels can travel up to PHYSICS_STEPS cells
// per frame (fast falls) without passing through each other.
#define PHYSICS_STEPS 4

// Example for NeoPixel Shield.  In this application we'd like to use it
// as a 5x8 tall matrix, with the USB port positioned at the top of the
// Arduino.  When held that way, the first pixel is at the top right, and
// lines are arranged in columns, progressive order.  The shield uses
// 800 KHz (v2) pixels that expect GRB color data.          NEO_MATRIX_COLUMNS + NEO_MATRIX_ZIGZAG,
Adafruit_NeoMatrix matrix = Adafruit_NeoMatrix(32, 8, 1, 2, DATA_PIN,
                            NEO_MATRIX_TOP     + NEO_MATRIX_LEFT +
                            NEO_MATRIX_COLUMNS    + NEO_MATRIX_ZIGZAG,
                            NEO_GRB            + NEO_KHZ800);

int16_t AcX, AcY, AcZ;

struct Point {
  float x;  // position in the matrix, including sub-pixel movements
  float y;
  int px;   // integer position in the matrix
  int py;   
  float vx; // velocity vector
  float vy;
};


Point points[DOTS];

int occupancy[32][16];


// flag for File SYstem activation
bool FSActive = false;

bool flagUpdated = false;


void initializePoints() {
  for (int x = 0; x < MATRIX_WIDTH; x++) {
      for (int y = 0; y < MATRIX_HEIGHT; y++) {
        occupancy[x][y] = -1;
      }
  }
  
  for (int i = 0; i < DOTS; i++) {
    bool isUnique;
    do {
      isUnique = true;
      // Generate random x and y values
      points[i].x = random(0, MATRIX_WIDTH );
      points[i].y = random(0, MATRIX_HEIGHT);
      points[i].px = points[i].x; // float to int cast
      points[i].py = points[i].y;
      points[i].vx = 0;
      points[i].vy = 0;
      

      // Check whether the new point overlaps an existing one
      for (int j = 0; j < i; j++) {
        if ((int)points[i].x == (int)points[j].x && (int)points[i].y == (int)points[j].y) {
          isUnique = false;
          break;
        }
      }
    } while (!isUnique); // Repeat until a free position is found

    occupancy[points[i].px][points[i].py] = i;
  }
  
}

uint16_t calculateColor(float vx, float vy) {
  // Squared speed
  float speedSq = vx * vx + vy * vy;
  
  // Maximum squared speed (speed is capped at MAX_SPEED)
  float maxSpeedSq = MAX_SPEED * MAX_SPEED;

  // Normalize squared speed to 0..255, in float: map() works on long and
  // would truncate every speed below 1 to 0
  uint8_t normalizedSpeed = constrain(speedSq / maxSpeedSq * 255.0, 0, 255);

  // Color depends on speed:
  // mostly blue when slow, mostly red when fast
  uint8_t red = normalizedSpeed;          // red grows with speed
  uint8_t blue = 255 - normalizedSpeed;   // blue decreases with speed
  uint8_t green = 0;                      // constant green

  // Return the computed color
  return matrix.Color(red, green, blue);
}


// Setup variables for the rainbow effect
uint8_t hue = 0;

void rainbowEffect() {
    // Loop over all LEDs
    for (int i = 0; i < NUM_PIXELS; i++) {
        matrix.setPixelColor(i, matrix.ColorHSV( hue * (255.0*i / NUM_PIXELS), 255, atoi(userdata.brightness) ));
    }
    matrix.show();  // Push colors to the LEDs
    hue++;           // Shift hue to animate
    delay(10);  // Delay controls the effect speed
}


uint32_t setPixelHeatColor(byte temperature) {
  // Rescale heat from 0-255 to 0-191
  byte t192 = round((temperature / 255.0) * 191);
  
  // Calculate ramp up from
  byte heatramp = t192 & 0x3F; // 0...63
  heatramp <<= 2; // scale up to 0...252
  
  // Figure out which third of the spectrum we're in:
  if(t192 > 0x80) {                    // hottest
    return matrix.Color(255, 255, heatramp);
  }
  else if(t192 > 0x40) {               // middle
    return matrix.Color(255, heatramp, 0);
     }
  else {                               // coolest
    return matrix.Color(heatramp, 0, 0);
  }
}

// FlameHeight - Use larger value for shorter flames, default=50.
// Sparks - Use larger value for more ignitions and a more active fire (between 0 to 255), default=100.
// DelayDuration - Use larger value for slower flame speed, default=10.

void Fire(int FlameHeight, int Sparks, int DelayDuration) {
  static byte heat[MATRIX_WIDTH][MATRIX_HEIGHT];
  int cooldown;
  
  // Cool down each cell a little
  for(int i = 0; i < MATRIX_HEIGHT; i++) {
    cooldown = random(0, ((FlameHeight * 10) / MATRIX_HEIGHT) + 2);
    if(cooldown > heat[0][i]) {
      heat[0][i] = 0;
    }
    else {
      heat[0][i] = heat[0][i] - cooldown;
    }
  }
  
  // Heat from each cell drifts up and diffuses slightly
  for(int k = (MATRIX_HEIGHT - 1); k >= 2; k--) {
    heat[0][k] = (heat[0][k - 1] + heat[0][k - 2] + heat[0][k - 2]) / 3;
  }
  
  // Randomly ignite new Sparks near bottom of the flame
  if(random(255) < Sparks) {
    int y = random(7);
    heat[0][y] = heat[0][y] + random(160, 255);
  }
  
  // Convert heat to LED colors
  for(int j = 0; j < MATRIX_HEIGHT; j++) {
    matrix.drawPixel(0,MATRIX_HEIGHT - j, setPixelHeatColor(heat[0][j]));
  }
  
  matrix.show();
  delay(DelayDuration);
}


void pixelRun() {
  matrix.clear();
  int k = (millis() / 50) % NUM_PIXELS;
  matrix.setPixelColor(k, Adafruit_NeoPixel::Color(255,255,255));
  matrix.show();
}


// Read a big-endian 16-bit value from the I2C buffer. The two reads are in
// separate statements: in "(Wire.read() << 8) | Wire.read()" C++ does not
// guarantee which read happens first.
static int16_t readWord() {
  uint8_t hi = Wire.read();
  uint8_t lo = Wire.read();
  return (int16_t)((hi << 8) | lo);
}

// Read the raw accelerometer registers (6 bytes from ACCEL_XOUT_H) into
// AcX, AcY, AcZ. Returns false if the MPU does not answer.
bool readAccelRaw() {
  Wire.beginTransmission(MPU);
  Wire.write(0x3B);                                   // ACCEL_XOUT_H
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom((uint8_t)MPU, (size_t)6, true) != 6) return false;
  AcX = readWord();                                   // 0x3B, 0x3C
  AcY = readWord();                                   // 0x3D, 0x3E
  AcZ = readWord();                                   // 0x3F, 0x40
  return true;
}

// Soft dead zone: |v| <= dz -> 0, otherwise v moved towards 0 by dz
// (no jump at the threshold)
static float deadZone(float v, float dz) {
  if (v > dz) return v - dz;
  if (v < -dz) return v + dz;
  return 0;
}

// Gravity direction on the matrix plane, filtered: gx, gy in -1..1
// (1 = that axis points straight down). On a failed reading the last
// filtered value is kept and false is returned; without MPU it stays 0.
bool readGravity(float &gx, float &gy) {
  static float fx = 0, fy = 0;
  gx = fx;
  gy = fy;
  if (!mpuOk || !readAccelRaw()) return false;

  float x = AcX - ACCEL_OFFSET_X;
  float y = AcY - ACCEL_OFFSET_Y;
  float z = AcZ - ACCEL_OFFSET_Z;
  float norm = sqrt(x * x + y * y + z * z);
  if (norm < 1000) return false;                      // implausible (< ~0.06 g)

  // x/|a| is what sin(atan2(x, sqrt(y^2+z^2))) computed before, without
  // the round trip through degrees and the int rounding
  fx += ACCEL_SMOOTHING * (x / norm - fx);
  fy += ACCEL_SMOOTHING * (y / norm - fy);
  gx = fx;
  gy = fy;
  return true;
}

// Calibration helper (not called): with the matrix lying flat, prints the
// average raw readings to copy into ACCEL_OFFSET_X/Y (Z: value - 16384)
void calibrateMPU() {
  long sumX = 0, sumY = 0, sumZ = 0;
  int n = 0;
  for (int i = 0; i < 100; i++) {
    if (readAccelRaw()) {
      sumX += AcX;
      sumY += AcY;
      sumZ += AcZ;
      n++;
    }
    delay(10); // Pause between readings
  }
  if (n == 0) {
    Serial.println("calibrateMPU: no MPU readings");
    return;
  }
  Serial.printf("offsetX: %ld offsetY: %ld offsetZ: %ld\n", sumX / n, sumY / n, sumZ / n);
}


// Liquid pixels helpers -------------------------------------------------

// true if (cx, cy) is inside the matrix and no pixel is there
static bool cellFree(int cx, int cy) {
  return cx >= 0 && cx < MATRIX_WIDTH && cy >= 0 && cy < MATRIX_HEIGHT
         && occupancy[cx][cy] == -1;
}

// velocity component after hitting a wall or another pixel:
// reversed and reduced, set to 0 when too slow
static float bounce(float v) {
  v = -v * BORDER_FRICTION;
  return fabs(v) < MIN_VELOCITY ? 0 : v;
}

// move pixel i to cell (cx, cy), at sub-cell position (nx, ny)
static void movePoint(int i, int cx, int cy, float nx, float ny) {
  occupancy[points[i].px][points[i].py] = -1;
  points[i].x = nx;
  points[i].y = ny;
  points[i].px = cx;
  points[i].py = cy;
  occupancy[cx][cy] = i;
}

// One physics step: gravity, speed cap, walls, collisions and sliding
static void stepLiquid(float dx, float dy) {
  for (int i = 0; i < DOTS; i++) {
    Point &p = points[i];

    // gravity is applied every frame, also against walls and other pixels
    p.vx = (p.vx + dx) * FRICTION;
    p.vy = (p.vy + dy) * FRICTION;

    // cap the speed before moving: at most one cell per frame
    float speed = sqrt(p.vx * p.vx + p.vy * p.vy);
    if (speed > MAX_SPEED) {
      p.vx *= MAX_SPEED / speed;
      p.vy *= MAX_SPEED / speed;
    }

    // target position, kept inside the matrix: hitting a wall bounces/stops
    float tx = p.x + p.vx;
    float ty = p.y + p.vy;
    if (tx < 0)                      { tx = 0;                p.vx = bounce(p.vx); }
    else if (tx > MATRIX_WIDTH - 1)  { tx = MATRIX_WIDTH - 1;  p.vx = bounce(p.vx); }
    if (ty < 0)                      { ty = 0;                p.vy = bounce(p.vy); }
    else if (ty > MATRIX_HEIGHT - 1) { ty = MATRIX_HEIGHT - 1; p.vy = bounce(p.vy); }

    // target cell (tx, ty >= 0 here, so the cast is a floor)
    int cx = (int)tx;
    int cy = (int)ty;

    // still in the same cell: just update the sub-cell position
    if (cx == p.px && cy == p.py) {
      p.x = tx;
      p.y = ty;
      continue;
    }

    // target cell free: move
    if (cellFree(cx, cy)) {
      movePoint(i, cx, cy, tx, ty);
      continue;
    }

    // target cell occupied: try to slide around the obstacle
    bool movX = (cx != p.px);
    bool movY = (cy != p.py);

    if (movX && movY) {
      // diagonal move blocked: move along one axis only, faster axis first;
      // the velocity on the blocked axis bounces/stops
      if (fabs(p.vx) >= fabs(p.vy)) {
        if (cellFree(cx, p.py)) { p.vy = bounce(p.vy); movePoint(i, cx, p.py, tx, p.y); continue; }
        if (cellFree(p.px, cy)) { p.vx = bounce(p.vx); movePoint(i, p.px, cy, p.x, ty); continue; }
      } else {
        if (cellFree(p.px, cy)) { p.vx = bounce(p.vx); movePoint(i, p.px, cy, p.x, ty); continue; }
        if (cellFree(cx, p.py)) { p.vy = bounce(p.vy); movePoint(i, cx, p.py, tx, p.y); continue; }
      }
    } else {
      // straight move blocked: try the two diagonal cells ahead, in random
      // order, so piles spread out like a liquid instead of stacking in columns
      int ax, ay, bx, by;
      if (movX) { ax = bx = cx;  ay = p.py - 1;  by = p.py + 1; }
      else      { ay = by = cy;  ax = p.px - 1;  bx = p.px + 1; }
      if (random(2)) { int t = ax; ax = bx; bx = t; t = ay; ay = by; by = t; }
      if (cellFree(ax, ay)) { movePoint(i, ax, ay, movX ? tx : ax + 0.5, movY ? ty : ay + 0.5); continue; }
      if (cellFree(bx, by)) { movePoint(i, bx, by, movX ? tx : bx + 0.5, movY ? ty : by + 0.5); continue; }
    }

    // completely blocked: stay, the moving components bounce/stop
    if (movX) p.vx = bounce(p.vx);
    if (movY) p.vy = bounce(p.vy);
  }
}

void liquidPixels() {
  // Movement vector caused by the device tilt (no MPU: no movement)
  float gx, gy;
  readGravity(gx, gy);
  float dx = -deadZone(gx, GRAVITY_DEADZONE);
  float dy = deadZone(gy, GRAVITY_DEADZONE);

  matrix.fillScreen(0);

  // several physics steps per frame, one drawing
  for (int step = 0; step < PHYSICS_STEPS; step++) {
    stepLiquid(dx, dy);
  }

  for (int i = 0; i < DOTS; i++) {
    uint16_t color = calculateColor(points[i].vx, points[i].vy);
    matrix.drawPixel(points[i].px, points[i].py, color );
  }
  matrix.show();

}

int scrollXpos = 32767;
// Map a Unicode code point to the Adafruit GFX built-in font (CP437).
// Characters the font does not have become a close ASCII letter or '?'.
static uint8_t unicodeToCp437(uint32_t cp) {
  if (cp < 0x80) return (uint8_t)cp;
  switch (cp) {
    case 0xE0: return 0x85; // à
    case 0xE1: return 0xA0; // á
    case 0xE2: return 0x83; // â
    case 0xE4: return 0x84; // ä
    case 0xE5: return 0x86; // å
    case 0xE7: return 0x87; // ç
    case 0xE8: return 0x8A; // è
    case 0xE9: return 0x82; // é
    case 0xEA: return 0x88; // ê
    case 0xEB: return 0x89; // ë
    case 0xEC: return 0x8D; // ì
    case 0xED: return 0xA1; // í
    case 0xEE: return 0x8C; // î
    case 0xEF: return 0x8B; // ï
    case 0xF1: return 0xA4; // ñ
    case 0xF2: return 0x95; // ò
    case 0xF3: return 0xA2; // ó
    case 0xF4: return 0x93; // ô
    case 0xF6: return 0x94; // ö
    case 0xF9: return 0x97; // ù
    case 0xFA: return 0xA3; // ú
    case 0xFB: return 0x96; // û
    case 0xFC: return 0x81; // ü
    case 0xC4: return 0x8E; // Ä
    case 0xC5: return 0x8F; // Å
    case 0xC7: return 0x80; // Ç
    case 0xC9: return 0x90; // É
    case 0xD1: return 0xA5; // Ñ
    case 0xD6: return 0x99; // Ö
    case 0xDC: return 0x9A; // Ü
    case 0xC0: case 0xC1: case 0xC2: return 'A'; // À Á Â (not in the font)
    case 0xC8: case 0xCA: case 0xCB: return 'E'; // È Ê Ë
    case 0xCC: case 0xCD: case 0xCE: return 'I'; // Ì Í Î
    case 0xD2: case 0xD3: case 0xD4: return 'O'; // Ò Ó Ô
    case 0xD9: case 0xDA: case 0xDB: return 'U'; // Ù Ú Û
    case 0xDF: return 0xE1; // ß
    case 0xB0: return 0xF8; // °
    case 0xA3: return 0x9C; // £
    case 0xA1: return 0xAD; // ¡
    case 0xBF: return 0xA8; // ¿
    case 0x2018: case 0x2019: return '\''; // ‘ ’
    case 0x201C: case 0x201D: return '"';  // “ ”
    case 0x2013: case 0x2014: return '-';  // – —
    case 0x2026: return '.';               // …
    default: return '?';
  }
}

// Convert UTF-8 text (as sent by the browser) to one byte per character
// for the GFX font. out must be at least as big as in (output is never longer).
static void utf8ToDisplay(const char *in, char *out, size_t outSize) {
  const uint8_t *p = (const uint8_t *)in;
  size_t o = 0;
  while (*p && o < outSize - 1) {
    uint32_t cp;
    int extra;
    if (*p < 0x80)                { cp = *p;        extra = 0; }
    else if ((*p & 0xE0) == 0xC0) { cp = *p & 0x1F; extra = 1; }
    else if ((*p & 0xF0) == 0xE0) { cp = *p & 0x0F; extra = 2; }
    else if ((*p & 0xF8) == 0xF0) { cp = *p & 0x07; extra = 3; }
    else                          { out[o++] = '?'; p++; continue; } // invalid lead byte
    p++;
    bool ok = true;
    for (int i = 0; i < extra; i++) {
      if ((*p & 0xC0) != 0x80) { ok = false; break; } // truncated sequence
      cp = (cp << 6) | (*p & 0x3F);
      p++;
    }
    out[o++] = ok ? (char)unicodeToCp437(cp) : '?';
  }
  out[o] = '\0';
}

// s is a plain C string: no String allocation on every frame
void setString(const char *s, uint32_t color, bool scroll) {
    int len = strlen(s);
    // char per line
    matrix.setTextSize(1);
    matrix.setTextColor( color );
    matrix.clear();
    if(len*6 <= MATRIX_WIDTH) {
      // short text
      int totPix = 6*len;
      int px = (MATRIX_WIDTH - totPix ) / 2;
      matrix.setCursor(px, MATRIX_HEIGHT/2 - 4 );
      matrix.print( s );
      matrix.show();
    } else {
      if(!scroll) {
        // no scrolling
        matrix.setCursor(0,0);
        matrix.setTextWrap(true);
        matrix.print( s );
        matrix.show();
      } else {
        // scrolling
        matrix.setTextWrap(false);
        int totScroll = 6*len;
        if(scrollXpos == 32767) {
          scrollXpos = MATRIX_WIDTH;
        }

        matrix.clear();
        matrix.setCursor(scrollXpos,MATRIX_HEIGHT/2 - 4);
        matrix.print( s );
        matrix.show();
        
        scrollXpos--;
        if (scrollXpos == -totScroll)
        {
          scrollXpos = MATRIX_WIDTH;
        }


      }

    } 
}

// Word-by-word display state (fixed text that does not fit on one line)
static int wordIndex = 0;              // next word to show
static unsigned long nextWordAt = 0;   // millis() when the next word is due

// Copy word number n (0-based, words separated by spaces) of s into out.
// Returns false if s has fewer than n+1 words.
static bool getWord(const char *s, int n, char *out, size_t outSize) {
  int i = 0;
  while (*s) {
    while (*s == ' ') s++;              // skip spaces before the word
    if (!*s) break;
    const char *start = s;
    while (*s && *s != ' ') s++;        // find the end of the word
    if (i == n) {
      size_t len = s - start;
      if (len >= outSize) len = outSize - 1;
      memcpy(out, start, len);
      out[len] = '\0';
      return true;
    }
    i++;
  }
  return false;
}

// Show s one word at a time, each for WORD_TIME_MS, then start over.
// A word that does not fit on one line wraps on two lines like before
// (setString without scroll); what does not fit in two lines is cut.
static void showWords(const char *s, uint32_t color) {
  if ((long)(millis() - nextWordAt) < 0) return;  // current word still on
  nextWordAt = millis() + WORD_TIME_MS;

  char word[sizeof(userdata.text)];
  if (!getWord(s, wordIndex, word, sizeof(word))) {
    wordIndex = 0;                                 // end of text: start over
    if (!getWord(s, 0, word, sizeof(word))) {      // no words at all
      matrix.clear();
      matrix.show();
      return;
    }
  }
  setString(word, color, false);
  wordIndex++;
}

void resetFlag(int i) {
  Serial.println("resetFlag = " + String(i));
  if( i == 5) {
    flagUpdated = false;
    wordIndex = 0;                // new settings: words start from the first
    nextWordAt = millis();
    Serial.println("flagUpdated reset");
    matrix.clear();
    matrix.setBrightness(atoi(userdata.brightness));
    delay(1000);
  }
}

// Parse two hex digits (e.g. "A0") into a byte
static uint8_t hexByte(const char *p) {
    char buf[3] = { p[0], p[1], '\0' };
    return (uint8_t)strtol(buf, nullptr, 16);
}

// Convert a hex color string (#RRGGBB) to a matrix color.
// Works on the C string directly: no String allocation on every frame.
// userdata.color is validated as #RRGGBB when read/saved (see ap-wifi.cpp).
uint32_t hexToColor(const char *hexColor) {
    // Strip the leading '#', if present
    if (hexColor[0] == '#') hexColor++;
    if (strlen(hexColor) < 6) return matrix.Color(255, 255, 255);

    // Parse RGB components
    uint8_t r = hexByte(hexColor);
    uint8_t g = hexByte(hexColor + 2);
    uint8_t b = hexByte(hexColor + 4);

    // Use the library Color() function
    return matrix.Color(r, g, b);
}

void show() { 


  // the settings page is saved, we can show something
  if(userdata.check[1] == '1') {

    // show the text (if the text is longer than 1 char)
    if((userdata.effect[0] == 'x' || userdata.effect[0] == 's') && !flagUpdated) {
      
      uint32_t color = hexToColor(userdata.color);
      
      // UTF-8 from the portal -> font characters (accented letters)
      static char displayText[sizeof(userdata.text)];
      utf8ToDisplay(userdata.text, displayText, sizeof(displayText));
      const char *s = displayText;
      if( userdata.effect[0] == 'x' ) {
        if (strlen(s) * 6 <= MATRIX_WIDTH) {
          // fits on one line: draw once, centered
          setString(s, color, false);
          flagUpdated = true;
        } else {
          // too long: one word at a time
          showWords(s, color);
          flagUpdated = false;
        }
        if(!AP_STATUS) { delay(TEXT_FRAME_MS);  }
      } else {
        // scroll
        setString(s, color, true);
        flagUpdated = false;
        if(!AP_STATUS) { delay(TEXT_FRAME_MS);  }
      }

    } 
    if(userdata.effect[0] == 'r'){
      rainbowEffect();
      flagUpdated = false;
    } 

    if(userdata.effect[0] == 'f'){
      Fire(50,50,10);
      flagUpdated = false;
    } 

    if(userdata.effect[0] == 'p'){
      pixelRun();
      flagUpdated = false;
    } 

    if(userdata.effect[0] == 'l'){
      liquidPixels();
      flagUpdated = false;
    } 
    
  }

}

// Debounced button: returns true once, when the button goes from released
// to pressed and stays pressed for BTN_DEBOUNCE_MS (INPUT_PULLUP: pressed = LOW)
bool buttonPressed() {
  static int lastReading = HIGH;     // last raw reading
  static int stableState = HIGH;     // last debounced state
  static unsigned long lastChange = 0;

  int reading = digitalRead(BTN_PIN);
  if (reading != lastReading) {
    lastReading = reading;
    lastChange = millis();
  }
  if (millis() - lastChange >= BTN_DEBOUNCE_MS && reading != stableState) {
    stableState = reading;
    return stableState == LOW;
  }
  return false;
}

// Button toggles the portal: press to open, press again to close
void checkButton() {
  if (!buttonPressed()) return;
  Serial.println("Button pressed");
  if (!AP_STATUS) {
    Serial.println("Start AP");
    startPortal();
  } else {
    Serial.println("Stop AP");
    requestPortalStop();
  }
}


void setup() {

  Serial.begin(115200);
  Serial.println("Hello World!");

  //
  // turn off the blue led of Wemos power
  pinMode(LED_BUILTIN, OUTPUT);
  digitalWrite(LED_BUILTIN, HIGH);

  //
  // accelerometer connection
  Wire.begin();
  Wire.beginTransmission(MPU);
  Wire.write(0x6B);  // PWR_MGMT_1 register
  Wire.write(0);     // set to zero (wakes up the MPU-6050)
  mpuOk = (Wire.endTransmission(true) == 0);   // 0 = the MPU acknowledged
  if (mpuOk) {
    // CONFIG register: digital low-pass filter ~44 Hz, less noise
    Wire.beginTransmission(MPU);
    Wire.write(0x1A);
    Wire.write(0x03);
    Wire.endTransmission(true);
    // WHO_AM_I, for information (0x68 on a genuine MPU-6050, clones differ)
    Wire.beginTransmission(MPU);
    Wire.write(0x75);
    Wire.endTransmission(false);
    Wire.requestFrom((uint8_t)MPU, (size_t)1, true);
    Serial.printf("MPU-6050 found, WHO_AM_I = 0x%02X\n", Wire.read());
  } else {
    Serial.println("MPU-6050 not found: liquid pixels will not move");
  }

  // read data from EEPROM
  readUserData();

  //
  // button
  pinMode(BTN_PIN,INPUT_PULLUP);

  //
  // LED matrix initialization
  initializePoints();
  matrix.begin();
  matrix.cp437(true);  // correct CP437 mapping for characters >= 176 (e.g. °)
  matrix.setBrightness(atoi(userdata.brightness));
  matrix.clear();
  delay(500);

  Serial.println( atoi(userdata.brightness) );

  //
  // LittleFS
  // Start the file subsystem, used to store HTML
  // CSS and other files for captive portal AP
  if (LittleFS.begin()) {
      Serial.println("LittleFS Active");
      FSActive = true;
  } else {
      Serial.println("Unable to activate LittleFS");
  }


  //
  // Try to use user an password to connect
  // to internet, result is stored in global wifi var
  connectToWifi();

  //
  // if wifi access is available, set time and date
  // from internet
  if(WIFI_STATUS) {

    // OK @todo set time and date

  } else {
    // NO wifi
  }  
}


// pause between frames while the portal is open: text effects skip their own
// delay(TEXT_FRAME_MS) when AP_STATUS is true, so pacing is done here
#define PORTAL_FRAME_MS TEXT_FRAME_MS

void loop() {
  static unsigned long nextFrame = 0;
  checkButton();
  if (AP_STATUS) {
    // serve the portal on every pass, keep the display running between requests
    handlePortal();
    if ((long)(millis() - nextFrame) < 0) return;
  }
  show();
  // the pause starts after show(), like delay(TEXT_FRAME_MS) does without the portal,
  // so frame time (and scroll speed) is the same in both modes
  nextFrame = millis() + PORTAL_FRAME_MS;


}
