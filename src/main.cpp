/**
 * 2024-12-14
 * LED MATRIX + WEMOS
 * 
 * 
 * this version is unstable when the matrix is held vertically
 */

#include<Wire.h>

const int MPU = 0x68;  // I2C address of the MPU-6050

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
#define DOTS 50   // number of liquid pixels

// Liquid pixels debug: 1 = each pixel has its own fixed color, to follow
// single pixels (e.g. whether they move while resting on a wall).
// 0 = normal effect: pixels colored by speed.
#define LIQUID_DEBUG 0

// Liquid pixels fix A: 1 = a pixel touching a wall (and a new pixel) is put
// at the center of its cell instead of on the cell edge. With 0 (original)
// a pixel on the left/top wall sits at x/y = 0.0 and must gain a whole cell
// to leave it, while one on the right/bottom wall sits at 31.0/15.0 and
// leaves with any tiny movement: two walls hold pixels, two release them.
#define LIQUID_FIX_WALLS 1

#if LIQUID_FIX_WALLS
#define CELL_POS 0.5    // position inside the cell: center
#else
#define CELL_POS 0.0    // original: cell edge
#endif

// Liquid pixels fix: 1 = a resting pixel with an occupied cell below it
// slides one cell sideways when both the side cell and the cell below that
// are free (only at the edge of a pile). Without it, with the matrix held
// vertical nothing pushes pixels sideways, so a column along a wall never
// collapses (the "L" shape). Deterministic, no random numbers.
#define LIQUID_SPREAD 1


// Text frame time in ms (pause after each frame): higher = slower scroll.
// Used both with the portal closed and open.
#define TEXT_FRAME_MS 70

// Fixed text too long for one line: one word at a time, for this long (ms)
#define WORD_TIME_MS 2000

#define FRICTION 0.85
#define BORDER_FRICTION 0.5
#define MIN_VELOCITY 1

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
      points[i].x = random(0, MATRIX_WIDTH ) + CELL_POS;
      points[i].y = random(0, MATRIX_HEIGHT) + CELL_POS;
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
  
  // Maximum expected squared speed
  float maxSpeedSq = 15.0; // Squared maximum speed

  // Normalize squared speed to 0..255
  uint8_t normalizedSpeed =  constrain(map(speedSq, 0, maxSpeedSq, 0, 255),0,255);

  // Color depends on speed:
  // mostly blue when slow, mostly red when fast
  uint8_t red = normalizedSpeed;          // red grows with speed
  uint8_t blue = 255 - normalizedSpeed;   // blue decreases with speed
  uint8_t green = 0;                      // constant green

  // Return the computed color
  return matrix.Color(red, green, blue);
}


// Rainbow effect: one full rainbow across the 32 columns, scrolling.
// Brightness comes only from matrix.setBrightness() (HSV value at max).
#define RAINBOW_FRAME_MS 20    // time between frames: higher = slower
#define RAINBOW_HUE_STEP 256   // hue shift per frame (65536 = full circle)

void rainbowEffect() {
  static uint16_t hue = 0;
  static unsigned long nextFrame = 0;

  if ((long)(millis() - nextFrame) < 0) return;
  nextFrame = millis() + RAINBOW_FRAME_MS;

  for (int x = 0; x < MATRIX_WIDTH; x++) {
    uint16_t h = hue + (uint32_t)x * 65536 / MATRIX_WIDTH;
    uint32_t c = Adafruit_NeoPixel::ColorHSV(h, 255, 255);   // 0x00RRGGBB
    matrix.drawFastVLine(x, 0, MATRIX_HEIGHT,
                         matrix.Color((c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF));
  }
  matrix.show();
  hue += RAINBOW_HUE_STEP;
}


// Fire effect: the heat of each cell rises one row per frame, moving one
// column left/right at random and cooling down by a random amount, so
// flames form tongues that flicker. The heat comes from an invisible row
// below the matrix, whose hot spots drift slowly along the bottom.
#define FIRE_FRAME_MS 40     // time between frames: higher = slower flames
#define FIRE_COOLING 30      // max cooling per row: higher = shorter flames
#define FIRE_SPOTS 7         // hot spot control points along the bottom

// Heat 0..255 -> black, red, orange, yellow (never white: less current)
static uint32_t fireColor(uint8_t h) {
  if (h < 85)  return matrix.Color(h * 3, 0, 0);
  if (h < 170) return matrix.Color(255, (h - 85) * 128 / 85, 0);
  return matrix.Color(255, 128 + (h - 170) * 92 / 85, (h - 170) * 40 / 85);
}

void fireEffect() {
  // row MATRIX_HEIGHT is the invisible heat source below the matrix
  static uint8_t heat[MATRIX_WIDTH][MATRIX_HEIGHT + 1];
  static int16_t spot[FIRE_SPOTS];     // current heat of the control points
  static int16_t target[FIRE_SPOTS];   // heat they are moving towards
  static unsigned long nextFrame = 0;

  if ((long)(millis() - nextFrame) < 0) return;
  nextFrame = millis() + FIRE_FRAME_MS;

  // Hot spots drift slowly towards random targets
  for (int k = 0; k < FIRE_SPOTS; k++) {
    if (abs(spot[k] - target[k]) < 8) target[k] = random(0, 256);
    spot[k] += (target[k] - spot[k]) / 8;
  }

  // Source row: control points interpolated along the bottom, plus flicker
  for (int x = 0; x < MATRIX_WIDTH; x++) {
    int pos = x * (FIRE_SPOTS - 1);          // position in 1/MATRIX_WIDTH steps
    int k = pos / MATRIX_WIDTH;
    int f = pos % MATRIX_WIDTH;
    int b = (spot[k] * (MATRIX_WIDTH - f) + spot[k + 1] * f) / MATRIX_WIDTH;
    heat[x][MATRIX_HEIGHT] = constrain(b + random(-30, 31), 0, 255);
  }

  // Heat rises: each cell moves up one row, shifted by -1/0/+1 columns,
  // and cools down
  for (int x = 0; x < MATRIX_WIDTH; x++) {
    for (int y = 1; y <= MATRIX_HEIGHT; y++) {
      int dx = constrain(x + 1 - (int)random(0, 3), 0, MATRIX_WIDTH - 1);
      int h = heat[x][y] - (int)random(0, FIRE_COOLING + 1);
      heat[dx][y - 1] = h > 0 ? h : 0;
    }
  }

  for (int x = 0; x < MATRIX_WIDTH; x++) {
    for (int y = 0; y < MATRIX_HEIGHT; y++) {
      matrix.drawPixel(x, y, fireColor(heat[x][y]));
    }
  }
  matrix.show();
}


void pixelRun() {
  matrix.clear();
  int k = (millis() / 50) % NUM_PIXELS;
  matrix.setPixelColor(k, Adafruit_NeoPixel::Color(255,255,255));
  matrix.show();
}


// Compute Pitch and Roll angles
float FunctionsPitchRoll(float A, float B, float C) {
  float DatoA, DatoB, Value;

  DatoA = A;
  DatoB = (B * B) + (C * C);
  DatoB = sqrt(DatoB);

  Value = atan2(DatoA, DatoB);
  Value = Value * 180 / 3.14;

  return Value;
}

void calibrateMPU() {
  
  float offsetX = 0, offsetY = 0, offsetZ = 0;
  for (int i = 0; i < 100; i++) {

    Wire.beginTransmission(MPU);
    Wire.write(0x3B); // starting with register 0x3B (ACCEL_XOUT_H)
    Wire.endTransmission(false);
    Wire.requestFrom((uint8_t)MPU,(size_t)14,true); // request a total of 14 registers
    AcX=( Wire.read()<<8|Wire.read() ); // 0x3B (ACCEL_XOUT_H) & 0x3C (ACCEL_XOUT_L)
    AcY=( Wire.read()<<8|Wire.read() ); // 0x3D (ACCEL_YOUT_H) & 0x3E (ACCEL_YOUT_L)
    AcZ=( Wire.read()<<8|Wire.read() ) ; // 0x3F (ACCEL_ZOUT_H) & 0x40 (ACCEL_ZOUT_L)

      offsetX += AcX;
      offsetY += AcY;
      offsetZ += AcZ;
      delay(10); // Pause between readings
  }
  offsetX /= 100;
  offsetY /= 100;
  offsetZ /= 100;

  Serial.println("offsetX: " + String(offsetX) + " offsetY: " + String(offsetY) + " offsetZ: " + String(offsetZ));

}


#if LIQUID_DEBUG
// Fixed color for pixel i, for any number of DOTS: the first 10 are easy to
// name, the others get hues spread with the golden ratio, so consecutive
// pixels never have similar colors.
uint16_t debugColor(int i) {
  static const uint8_t named[10][3] = {
    {255, 0, 0},     {0, 255, 0},   {0, 0, 255},   {255, 255, 0},  {0, 255, 255},  // red green blue yellow cyan
    {255, 0, 255},   {255, 255, 255}, {255, 100, 0}, {120, 0, 255}, {255, 80, 120} // magenta white orange purple pink
  };
  if (i < 10) return matrix.Color(named[i][0], named[i][1], named[i][2]);
  uint16_t hue = (uint16_t)(fmod(i * 0.618034, 1.0) * 65535);
  uint32_t c = Adafruit_NeoPixel::ColorHSV(hue, 255, 255);   // 0x00RRGGBB
  return matrix.Color((c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF);
}
#endif

#if LIQUID_SPREAD
static bool isFreeCell(int x, int y) {
  return x >= 0 && x < MATRIX_WIDTH && y >= 0 && y < MATRIX_HEIGHT && occupancy[x][y] == -1;
}

// Let pixels at the edge of a pile slide sideways, so piles level out.
// (dx, dy) is the gravity push computed from the accelerometer.
static void liquidSpread(float dx, float dy) {
  // Matrix about flat: no clear "down", nothing to do
  if (fabs(dx) < 0.5 && fabs(dy) < 0.5) return;

  // "Down" is the main axis of gravity
  int gx = 0, gy = 0;
  if (fabs(dx) >= fabs(dy)) gx = (dx > 0) ? 1 : -1;
  else                      gy = (dy > 0) ? 1 : -1;

  for (int i = 0; i < DOTS; i++) {
    // Only resting pixels
    if (fabs(points[i].vx) + fabs(points[i].vy) > 0.5) continue;

    // Only pixels resting on another pixel (not on the floor wall)
    int bx = points[i].px + gx;
    int by = points[i].py + gy;
    if (bx < 0 || bx >= MATRIX_WIDTH || by < 0 || by >= MATRIX_HEIGHT) continue;
    if (occupancy[bx][by] == -1) continue;

    // Try both sides; odd/even pixels start from opposite sides (symmetry)
    for (int k = 0; k < 2; k++) {
      int s = ((i & 1) ^ k) ? 1 : -1;
      int sx = gx ? 0 : s;
      int sy = gx ? s : 0;
      if (isFreeCell(points[i].px + sx, points[i].py + sy) &&
          isFreeCell(bx + sx, by + sy)) {
        occupancy[points[i].px][points[i].py] = -1;
        points[i].px += sx;
        points[i].py += sy;
        if (gx) points[i].y = points[i].py + CELL_POS;
        else    points[i].x = points[i].px + CELL_POS;
        occupancy[points[i].px][points[i].py] = i;
        break;
      }
    }
  }
}
#endif

void liquidPixels() {
  Wire.beginTransmission(MPU);
  Wire.write(0x3B); // starting with register 0x3B (ACCEL_XOUT_H)
  Wire.endTransmission(false);
  Wire.requestFrom((uint8_t)MPU,(size_t)14,true); // request a total of 14 registers
  AcX=( Wire.read()<<8|Wire.read() ); // 0x3B (ACCEL_XOUT_H) & 0x3C (ACCEL_XOUT_L)
  AcY=( Wire.read()<<8|Wire.read() ); // 0x3D (ACCEL_YOUT_H) & 0x3E (ACCEL_YOUT_L)
  AcZ=( Wire.read()<<8|Wire.read() ) ; // 0x3F (ACCEL_ZOUT_H) & 0x40 (ACCEL_ZOUT_L)


  // Accelerometer offsets, calibrated 2026-12-11 with the matrix standing
  // on each of its 4 sides (offset = average of the +1g and -1g readings):
  // X = (16540 - 16094) / 2 = 223, Y = (16050 - 16580) / 2 = -265.
  // The old values (X 1090, Y -1454) added a fake 3-4 degree tilt that kept
  // pushing the pixels against two walls.
  float normX = AcX - 223;
  float normY = AcY + 265;
  float normZ = AcZ + 10;

  int Roll = int(FunctionsPitchRoll(normX, normY, normZ));   // Roll angle
  int Pitch = int(FunctionsPitchRoll(normY, normX, normZ));  // Pitch angle


  // Movement vector caused by the device tilt
  float dx = -sin(Roll * PI / 180.0);
  float dy = sin(Pitch * PI / 180.0);

#if LIQUID_DEBUG
  // Diagnostics, once a second on the serial monitor: raw accelerometer,
  // angles and the push applied to the pixels. With the matrix held still
  // and vertical, the push across (the axis parallel to the floor) should be
  // about 0: a steady non-zero value is a sensor offset error.
  static unsigned long nextDiag = 0;
  if ((long)(millis() - nextDiag) >= 0) {
    nextDiag = millis() + 1000;
    Serial.printf("ACC raw X=%6d Y=%6d Z=%6d | norm X=%6.0f Y=%6.0f Z=%6.0f | Roll=%4d Pitch=%4d | dx=%+.2f dy=%+.2f\n",
                  AcX, AcY, AcZ, normX, normY, normZ, Roll, Pitch, dx, dy);
  }
#endif

  matrix.fillScreen(0);

  
  for (int i = 0; i < DOTS; i++) {

    float tx = points[i].x + points[i].vx;
    float ty = points[i].y + points[i].vy;

    // new position to check
    int ntx = trunc(tx);
    int nty = trunc(ty);

    bool border=false;
    if (ntx<0 || ntx>31 || nty<0 || nty>15) {
      // border collision
      border= true;

      if (ntx > 31) {
        points[i].vx = -points[i].vx * BORDER_FRICTION;
        if( abs(points[i].vx) < MIN_VELOCITY) points[i].vx = 0;
        ntx = 31;
        tx = 31 + CELL_POS;
      }
      if (ntx < 0) {
        points[i].vx = -points[i].vx * BORDER_FRICTION;
        if( abs(points[i].vx) < MIN_VELOCITY) points[i].vx = 0;
        ntx=0;
        tx = 0 + CELL_POS;
      }

      if (nty > 15) {
        points[i].vy = -points[i].vy * BORDER_FRICTION;
        if( abs(points[i].vy) < MIN_VELOCITY) points[i].vy = 0;
        nty = 15;
        ty = 15 + CELL_POS;
      }
      if (nty < 0) {
        points[i].vy = -points[i].vy * BORDER_FRICTION;
        if( abs(points[i].vy) < MIN_VELOCITY) points[i].vy = 0;
        nty = 0;
        ty = 0 + CELL_POS;

      }
      

    }


    if(-1 != occupancy[ntx][nty] && occupancy[ntx][nty] != i) {
      // collision
      
      int j = occupancy[ntx][nty];

      if (j >= 0 && j < DOTS) {

        // CALC relative velocity for collision
        float Dvx= points[j].vx  -points[i].vx;
        float Dvy= points[j].vy  -points[i].vy;

        points[i].vx = (points[i].vx + Dvx)* FRICTION ;
        points[i].vy = (points[i].vy + Dvy)* FRICTION ;
        
        points[j].vx = (points[j].vx  - Dvx) * FRICTION;
        points[j].vy = (points[j].vy  - Dvy) * FRICTION;          
        
      }

    } else {
      
      // free
      if(!border) {
        points[i].vy = (points[i].vy  + dy)* FRICTION;
        points[i].vx = (points[i].vx  + dx)* FRICTION;

      }
    }


    if ( (-1 == occupancy[ntx][nty] || occupancy[ntx][nty] == i) ) {
      occupancy[points[i].px][points[i].py] = -1;
      // free, new position is available
      points[i].x = tx;
      points[i].y = ty;
      points[i].px = ntx;
      points[i].py = nty;
      occupancy[ntx][nty] = i;
    }


  }

#if LIQUID_SPREAD
  liquidSpread(dx, dy);
#endif

  for (int i = 0; i < DOTS; i++) {
#if LIQUID_DEBUG
    uint16_t color = debugColor(i);
#else
    uint16_t color = calculateColor(points[i].vx, points[i].vy);
#endif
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
      fireEffect();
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
  Wire.endTransmission(true);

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
