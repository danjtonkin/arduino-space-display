// ============================================================
// Porthole: a tiny window into space for a round GC9A01 display
// on an ESP32-C3 Super Mini (same hardware and wiring as clock).
//
// It cycles through four live views:
//   EARTH   a rotating 3D globe lit by the real sun for this exact
//           moment: true day/night line, city lights on the night
//           side, drifting clouds, sun glint on the oceans, and the
//           International Space Station where it is right now.
//   MOON    the Moon with tonight's real phase.
//   SUN     photos of the Sun taken minutes ago by NASA's Solar
//           Dynamics Observatory, in three kinds of light.
//   SOLAR SYSTEM  where every planet is today.
//
// Time comes from NTP. The ISS position and the Sun photos come
// over HTTPS (certificates are verified against the built-in
// CA bundle). Everything else is computed on the chip.
// ============================================================
#pragma GCC optimize ("O2")     // the per-pixel loops want speed more than small code
#include <Arduino.h>
#include <WiFi.h>
#include <NetworkClientSecure.h>
#include <HTTPClient.h>
#include <time.h>
#include <sys/time.h>
#include <esp_partition.h>
#define LGFX_USE_V1
#include <LovyanGFX.hpp>

#include "secrets.h"
#include "assets.h"

// ============================================================
// Settings
// ============================================================
// POSIX timezone string. US Central (CST/CDT with daylight saving).
// Eastern: "EST5EDT,M3.2.0,M11.1.0"  Mountain: "MST7MDT,M3.2.0,M11.1.0"
// Pacific: "PST8PDT,M3.2.0,M11.1.0"  UK: "GMT0BST,M3.5.0/1,M10.5.0"
const char* TZ_INFO = "CST6CDT,M3.2.0,M11.1.0";

// Roughly where you are. The Earth view starts over this spot and marks
// it with a small dot. A negative latitude also flips the Moon the way
// it looks from the southern hemisphere.
const float HOME_LAT = 39.0f;
const float HOME_LON = -96.0f;
const bool  SHOW_HOME = true;

const bool USE_24_HOUR = false;

// How long each view stays up, in milliseconds
const uint32_t EARTH_MS  = 50000;
const uint32_t MOON_MS   = 18000;
const uint32_t SUN_MS    = 7000;     // per photo (up to three)
const uint32_t ORRERY_MS = 20000;

const float EARTH_SPIN_DEG_PER_SEC = 4.5f;

// Set to false if the picture looks like a photo negative (white space,
// dark sun). Some GC9A01 panels are wired one way, some the other.
const bool INVERT_COLORS = true;
// Set to true if blue things look red/brown (oceans, the planet Earth) and
// the red Sun photo looks blue.
const bool SWAP_RED_BLUE = false;

// Pressing the BOOT button skips to the next view
const int BUTTON_PIN = 9;

// ============================================================
// Display configuration (same wiring as clock / statusled)
// ============================================================
class LGFX : public lgfx::LGFX_Device
{
    lgfx::Panel_GC9A01 _panel_instance;
    lgfx::Bus_SPI _bus_instance;

public:
    LGFX(void)
    {
        {
            auto cfg = _bus_instance.config();
            cfg.spi_host = SPI2_HOST;
            cfg.spi_mode = 0;
            cfg.freq_write = 40000000;
            cfg.freq_read  = 16000000;
            cfg.spi_3wire = false;
            cfg.use_lock = true;
            cfg.dma_channel = SPI_DMA_CH_AUTO;
            cfg.pin_sclk = 4;
            cfg.pin_mosi = 6;
            cfg.pin_miso = -1;
            cfg.pin_dc   = 3;
            _bus_instance.config(cfg);
            _panel_instance.setBus(&_bus_instance);
        }
        {
            auto cfg = _panel_instance.config();
            cfg.pin_cs   = 7;
            cfg.pin_rst  = 2;
            cfg.pin_busy = -1;
            cfg.panel_width  = 240;
            cfg.panel_height = 240;
            cfg.memory_width  = 240;
            cfg.memory_height = 240;
            cfg.offset_x = 0;
            cfg.offset_y = 0;
            cfg.offset_rotation = 0;
            cfg.dummy_read_pixel = 8;
            cfg.dummy_read_bits = 1;
            cfg.readable = false;
            cfg.invert = INVERT_COLORS;
            cfg.rgb_order = SWAP_RED_BLUE;
            cfg.dlen_16bit = false;
            cfg.bus_shared = false;
            _panel_instance.config(cfg);
        }
        setPanel(&_panel_instance);
    }
};

LGFX display;
// There isn't enough RAM for a full-screen frame buffer next to WiFi and
// HTTPS, so every frame is drawn in two halves ("bands"): top half drawn
// and sent to the screen, then the bottom half. bandY is the screen row
// where the band being drawn starts.
const int W = 240;
const int BAND_H = 120;
LGFX_Sprite fb(&display);    // one band
LGFX_Sprite cap(&display);   // caption mask (8-bit)
uint16_t frameMemory[W * BAND_H];
uint16_t* const fbuf = frameMemory;   // raw pixels (byte-swapped RGB565)
int bandY = 0;

const float CEN = 119.5f;    // centre of the screen

// ============================================================
// Types (kept up here so Arduino's auto-prototypes can see them)
// ============================================================
struct Star { uint8_t x, y, bright, phase; };

struct IssOrbit
{
    bool   valid;
    double t0;         // unix time of the fix
    float  u0;         // argument of latitude at t0 (radians)
    float  lonNode;    // longitude of the ascending node at t0 (degrees)
    uint32_t fetchedMs;
};

struct SunShot
{
    bool     valid;
    uint32_t offset;   // where the JPEG sits in the photo partition
    size_t   len;
    time_t   taken;    // from the Last-Modified header
};

struct Planet
{
    const char* name;
    float a, e;                // only e is used for the drawing
    double L0, Ldot;           // mean longitude, deg and deg/century
    float w0, wdot;            // longitude of perihelion
    float size;
    uint8_t r, g, b;
};

enum Scene { SC_EARTH, SC_MOON, SC_SUN, SC_ORRERY, SC_COUNT };

// ============================================================
// Small helpers
// ============================================================
static inline uint16_t C(uint8_t r, uint8_t g, uint8_t b) { return lgfx::color565(r, g, b); }

// 8-bit RGB -> the byte-swapped RGB565 the frame buffer stores
static inline uint16_t packSw(uint32_t r, uint32_t g, uint32_t b)
{
    uint32_t c = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
    return (uint16_t)((c >> 8) | (c << 8));
}

static inline void unpackSw(uint16_t v, uint32_t& r, uint32_t& g, uint32_t& b)
{
    uint32_t c = ((v >> 8) | (v << 8)) & 0xFFFF;
    r = (c >> 8) & 0xF8;
    g = (c >> 3) & 0xFC;
    b = (c << 3) & 0xF8;
}

static inline void addPixel(int x, int y, uint32_t ar, uint32_t ag, uint32_t ab)
{
    y -= bandY;
    if ((unsigned)x >= (unsigned)W || (unsigned)y >= (unsigned)BAND_H) return;
    uint32_t r, g, b;
    uint16_t* p = &fbuf[y * W + x];
    unpackSw(*p, r, g, b);
    r += ar; if (r > 255) r = 255;
    g += ag; if (g > 255) g = 255;
    b += ab; if (b > 255) b = 255;
    *p = packSw(r, g, b);
}

static inline float smooth(float a, float b, float x)
{
    float t = (x - a) / (b - a);
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    return t * t * (3 - 2 * t);
}

static inline float easeOut(float t)
{
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    float u = 1 - t;
    return 1 - u * u * u;
}

static inline void clearBand() { memset(fbuf, 0, sizeof(frameMemory)); }

static inline float wrap180(float d)
{
    d = fmodf(d, 360.0f);
    if (d > 180) d -= 360;
    if (d < -180) d += 360;
    return d;
}

static inline double wrap360d(double d)
{
    d = fmod(d, 360.0);
    if (d < 0) d += 360.0;
    return d;
}

// ============================================================
// Time
// ============================================================
double timeOffset = 0;       // test hook: seconds added to the real time

bool timeValid()
{
    return time(nullptr) > 1700000000;   // after Nov 2023 = NTP has synced
}

double realUnix()
{
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    return tv.tv_sec + tv.tv_usec * 1e-6;
}

double nowUnix() { return realUnix() + timeOffset; }

void formatClock(double unixTime, char* out, size_t n)
{
    time_t s = (time_t)unixTime;
    struct tm t;
    localtime_r(&s, &t);
    if (USE_24_HOUR)
        snprintf(out, n, "%02d:%02d", t.tm_hour, t.tm_min);
    else
    {
        int h = t.tm_hour % 12;
        if (h == 0) h = 12;
        snprintf(out, n, "%d:%02d %s", h, t.tm_min, t.tm_hour < 12 ? "AM" : "PM");
    }
}

const char* MONTH_NAMES[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                              "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };

// ============================================================
// Astronomy (low-precision formulas, plenty for a 240 px screen)
// ============================================================
static inline double daysSinceJ2000(double unixTime)
{
    return unixTime / 86400.0 + 2440587.5 - 2451545.0;
}

// Where the sun is straight overhead, plus its ecliptic longitude
void sunPosition(double unixTime, float& subLat, float& subLon, float& eclLon)
{
    double n = daysSinceJ2000(unixTime);
    double L = wrap360d(280.460 + 0.9856474 * n);
    double g = wrap360d(357.528 + 0.9856003 * n) * DEG_TO_RAD;
    double lam = (L + 1.915 * sin(g) + 0.020 * sin(2 * g)) * DEG_TO_RAD;
    double eps = (23.439 - 0.0000004 * n) * DEG_TO_RAD;
    double ra = atan2(cos(eps) * sin(lam), cos(lam)) * RAD_TO_DEG;
    double dec = asin(sin(eps) * sin(lam)) * RAD_TO_DEG;
    double gmst = wrap360d(280.46061837 + 360.98564736629 * n);
    subLat = dec;
    subLon = wrap180((float)(ra - gmst));
    eclLon = wrap360d(lam * RAD_TO_DEG);
}

// Moon: angle from the sun (0 = new, 180 = full, 0..360) and lit fraction
void moonPhase(double unixTime, float& elong, float& fraction)
{
    double d = daysSinceJ2000(unixTime);
    double Lp = wrap360d(218.316 + 13.176396 * d);
    double Mp = wrap360d(134.963 + 13.064993 * d) * DEG_TO_RAD;
    double F  = wrap360d(93.272 + 13.229350 * d) * DEG_TO_RAD;
    double D  = wrap360d(297.850 + 12.190749 * d) * DEG_TO_RAD;
    double M  = wrap360d(357.529 + 0.98560028 * d) * DEG_TO_RAD;
    double lam = Lp
        + 6.289 * sin(Mp) - 1.274 * sin(Mp - 2 * D) + 0.658 * sin(2 * D)
        + 0.214 * sin(2 * Mp) - 0.186 * sin(M) - 0.114 * sin(2 * F)
        - 0.059 * sin(2 * Mp - 2 * D) - 0.057 * sin(Mp - 2 * D + M)
        + 0.053 * sin(Mp + 2 * D) + 0.046 * sin(2 * D - M)
        + 0.041 * sin(Mp - M) - 0.035 * sin(D) - 0.031 * sin(Mp + M);
    double beta = 5.128 * sin(F) * DEG_TO_RAD;

    float sLat, sLon, sunLam;
    sunPosition(unixTime, sLat, sLon, sunLam);
    double e = wrap360d(lam - sunLam);
    elong = e;
    fraction = (1.0 - cos(e * DEG_TO_RAD) * cos(beta)) * 0.5;
}

const char* phaseName(float elong)
{
    if (elong < 12)  return "New Moon";
    if (elong < 80)  return "Waxing Crescent";
    if (elong < 100) return "First Quarter";
    if (elong < 168) return "Waxing Gibbous";
    if (elong < 192) return "Full Moon";
    if (elong < 260) return "Waning Gibbous";
    if (elong < 280) return "Last Quarter";
    if (elong < 348) return "Waning Crescent";
    return "New Moon";
}

// Planets: JPL approximate Keplerian elements (J2000, valid 1800-2050)
const Planet PLANETS[8] = {
    { "Mercury", 0.387f, 0.20563593f, 252.25032350, 149472.67411175,  77.45779628f,  0.16047689f, 2.0f, 190, 180, 170 },
    { "Venus",   0.723f, 0.00677672f, 181.97909950,  58517.81538729, 131.60246718f,  0.00268329f, 3.0f, 255, 225, 160 },
    { "Earth",   1.000f, 0.01671123f, 100.46457166,  35999.37244981, 102.93768193f,  0.32327364f, 3.2f,  70, 150, 255 },
    { "Mars",    1.524f, 0.09339410f,  -4.55343205,  19140.30268499, -23.94362959f,  0.44441088f, 2.5f, 255, 100,  60 },
    { "Jupiter", 5.203f, 0.04838624f,  34.39644051,   3034.74612775,  14.72847983f,  0.21252668f, 5.5f, 235, 190, 150 },
    { "Saturn",  9.537f, 0.05386179f,  49.95424423,   1222.49362201,  92.59887831f, -0.41897216f, 4.5f, 240, 215, 150 },
    { "Uranus", 19.189f, 0.04725744f, 313.23810451,    428.48202785, 170.95427630f,  0.40805281f, 3.6f, 150, 230, 235 },
    { "Neptune",30.070f, 0.00859048f, -55.12002969,    218.45945325,  44.96476227f, -0.32241464f, 3.6f,  90, 130, 255 },
};

// Heliocentric ecliptic longitude in degrees
float planetLongitude(int i, double unixTime)
{
    const Planet& p = PLANETS[i];
    double T = daysSinceJ2000(unixTime) / 36525.0;
    float w = p.w0 + p.wdot * (float)T;
    float M = (float)wrap360d(p.L0 + p.Ldot * T - w) * DEG_TO_RAD;
    float E = M;
    for (int k = 0; k < 6; k++) E = M + p.e * sinf(E);
    float nu = 2 * atan2f(sqrtf(1 + p.e) * sinf(E * 0.5f), sqrtf(1 - p.e) * cosf(E * 0.5f));
    return nu * RAD_TO_DEG + w;
}

// ============================================================
// ISS: a circular-orbit model fitted to two positions from the
// internet, so the station keeps moving smoothly between fetches.
// ============================================================
const float ISS_INC = 51.64f * DEG_TO_RAD;
const float ISS_RATE = 2 * PI * 15.497f / 86400.0f;    // radians per second
const float EARTH_RATE = 360.0f / 86164.1f;            // degrees per second

IssOrbit iss = { false, 0, 0, 0, 0 };
SemaphoreHandle_t dataLock;

void issAt(const IssOrbit& o, double t, float& lat, float& lon)
{
    float dt = (float)(t - o.t0);
    float u = o.u0 + ISS_RATE * dt;
    float su = sinf(u), cu = cosf(u);
    lat = asinf(sinf(ISS_INC) * su) * RAD_TO_DEG;
    lon = wrap180(o.lonNode + atan2f(cosf(ISS_INC) * su, cu) * RAD_TO_DEG - EARTH_RATE * dt);
}

IssOrbit fitIss(double t1, float lat1, float lon1, float lat2)
{
    IssOrbit o;
    float s = sinf(lat1 * DEG_TO_RAD) / sinf(ISS_INC);
    if (s > 1) s = 1;
    if (s < -1) s = -1;
    float u = asinf(s);
    if (lat2 < lat1) u = PI - u;             // heading south
    o.u0 = u;
    o.lonNode = lon1 - atan2f(cosf(ISS_INC) * sinf(u), cosf(u)) * RAD_TO_DEG;
    o.t0 = t1;
    o.valid = true;
    o.fetchedMs = millis();
    return o;
}

// ============================================================
// Network: one background task does all the fetching so the
// picture never freezes.
// ============================================================
const int SUN_SLOTS = 3;
const char* SUN_URLS[SUN_SLOTS] = {
    "https://sdo.gsfc.nasa.gov/assets/img/latest/latest_256_0304.jpg",
    "https://sdo.gsfc.nasa.gov/assets/img/latest/latest_256_0171.jpg",
    "https://sdo.gsfc.nasa.gov/assets/img/latest/latest_256_HMIIC.jpg",
};
const char* SUN_LABELS[SUN_SLOTS] = { "ultraviolet 304", "ultraviolet 171", "visible light" };
SunShot sunShots[SUN_SLOTS] = {};

const uint32_t ISS_REFRESH_MS = 180000;
const uint32_t SUN_REFRESH_MS = 15 * 60000;
const uint32_t RETRY_MS = 30000;
const size_t   SUN_MAX_BYTES = 120000;

// The photos are kept in the spare flash partition instead of RAM (HTTPS
// needs most of the free RAM while it runs). The partition is memory-mapped,
// so the JPEG decoder reads them in place. Each download goes to the next
// free stretch, round and round, which spreads the wear: at three photos
// every 15 minutes a sector is rewritten only a few times a day.
const esp_partition_t* sunPart = nullptr;
const uint8_t* sunMap = nullptr;
uint32_t sunWritePos = 0;

void initSunStore()
{
    sunPart = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, nullptr);
    if (!sunPart) { Serial.println("No spare flash partition: Sun view disabled"); return; }
    const void* ptr = nullptr;
    esp_partition_mmap_handle_t handle;
    if (esp_partition_mmap(sunPart, 0, sunPart->size, ESP_PARTITION_MMAP_DATA, &ptr, &handle) != ESP_OK)
    {
        Serial.println("Could not map the photo partition: Sun view disabled");
        sunPart = nullptr;
        return;
    }
    sunMap = (const uint8_t*)ptr;
    Serial.printf("Photo store: %u KB of flash\n", (unsigned)(sunPart->size / 1024));
}

int64_t daysFromCivil(int y, int m, int d)
{
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

// "Sun, 06 Dec 2026 02:32:07 GMT" -> unix time (0 if it doesn't parse)
time_t parseHttpDate(const char* s)
{
    int d, y, hh, mm, ss;
    char mon[4] = {};
    if (sscanf(s, "%*3s, %d %3s %d %d:%d:%d", &d, mon, &y, &hh, &mm, &ss) != 6) return 0;
    int m = 0;
    for (int i = 0; i < 12; i++)
        if (strcmp(mon, MONTH_NAMES[i]) == 0) m = i + 1;
    if (m == 0) return 0;
    return (time_t)(daysFromCivil(y, m, d) * 86400 + hh * 3600 + mm * 60 + ss);
}

bool fetchIss()
{
    NetworkClientSecure client;
    client.useBuiltinCACertBundle();
    HTTPClient http;
    http.setTimeout(8000);
    http.setConnectTimeout(8000);

    long t1 = (long)realUnix();
    char url[128];
    snprintf(url, sizeof(url),
             "https://api.wheretheiss.at/v1/satellites/25544/positions?timestamps=%ld,%ld", t1, t1 + 60);
    if (!http.begin(client, url)) return false;
    int code = http.GET();
    if (code != 200)
    {
        Serial.printf("ISS fetch failed: %d\n", code);
        http.end();
        return false;
    }
    String body = http.getString();
    http.end();

    float lat[2], lon[2];
    int from = 0;
    for (int i = 0; i < 2; i++)
    {
        int a = body.indexOf("\"latitude\":", from);
        int b = body.indexOf("\"longitude\":", from);
        if (a < 0 || b < 0) { Serial.println("ISS: unexpected reply"); return false; }
        lat[i] = atof(body.c_str() + a + 11);
        lon[i] = atof(body.c_str() + b + 12);
        from = b + 12;
    }

    IssOrbit o = fitIss(t1, lat[0], lon[0], lat[1]);
    float pLat, pLon;
    issAt(o, t1 + 60, pLat, pLon);
    Serial.printf("ISS: %.2f, %.2f heading %s (model check after 60 s: off by %.2f, %.2f deg)\n",
                  lat[0], lon[0], lat[1] > lat[0] ? "north" : "south",
                  pLat - lat[1], wrap180(pLon - lon[1]));

    xSemaphoreTake(dataLock, portMAX_DELAY);
    iss = o;
    xSemaphoreGive(dataLock);
    return true;
}

bool fetchSun(int slot)
{
    if (!sunPart) return true;       // nothing to do, and don't retry

    NetworkClientSecure client;
    client.useBuiltinCACertBundle();
    HTTPClient http;
    http.setTimeout(10000);
    http.setConnectTimeout(8000);
    const char* keep[] = { "Last-Modified" };
    http.collectHeaders(keep, 1);

    if (!http.begin(client, SUN_URLS[slot])) return false;
    int code = http.GET();
    int size = http.getSize();
    if (code != 200 || size <= 1000 || size > (int)SUN_MAX_BYTES)
    {
        Serial.printf("Sun %d fetch failed: code %d size %d\n", slot, code, size);
        http.end();
        return false;
    }

    // Next free stretch of flash (whole 4 KB sectors). The photo currently
    // on show stays untouched until the new one is completely written.
    uint32_t bytes = (size + 4095) & ~4095u;
    uint32_t off = sunWritePos;
    if (off + bytes > sunPart->size) off = 0;
    bool ok = esp_partition_erase_range(sunPart, off, bytes) == ESP_OK;

    NetworkClient* stream = http.getStreamPtr();
    uint8_t chunk[1024];
    int got = 0;
    bool jpeg = false;
    uint32_t lastData = millis();
    while (ok && got < size && millis() - lastData < 10000)
    {
        int want = size - got;
        if (want > (int)sizeof(chunk)) want = sizeof(chunk);
        int n = stream->read(chunk, want);
        if (n > 0)
        {
            if (got == 0) jpeg = n > 2 && chunk[0] == 0xFF && chunk[1] == 0xD8;
            ok = esp_partition_write(sunPart, off + got, chunk, n) == ESP_OK;
            got += n;
            lastData = millis();
        }
        else if (!http.connected()) break;
        else vTaskDelay(pdMS_TO_TICKS(5));
    }
    time_t taken = parseHttpDate(http.header("Last-Modified").c_str());
    http.end();
    sunWritePos = off + bytes;

    if (!ok || got != size || !jpeg)
    {
        Serial.printf("Sun %d: incomplete or not a JPEG (%d of %d)\n", slot, got, size);
        return false;
    }

    xSemaphoreTake(dataLock, portMAX_DELAY);
    sunShots[slot].offset = off;
    sunShots[slot].len = size;
    sunShots[slot].taken = taken;
    sunShots[slot].valid = true;
    xSemaphoreGive(dataLock);
    Serial.printf("Sun %d (%s): %d bytes, taken %ld s ago, free heap %u\n", slot, SUN_LABELS[slot],
                  size, taken ? (long)(realUnix() - taken) : -1L, ESP.getFreeHeap());
    return true;
}

void netTask(void*)
{
    uint32_t issNext = 0;
    uint32_t sunNext[SUN_SLOTS] = { 0, 0, 0 };
    for (;;)
    {
        vTaskDelay(pdMS_TO_TICKS(400));
        if (WiFi.status() != WL_CONNECTED || !timeValid()) continue;

        uint32_t now = millis();
        if ((int32_t)(now - issNext) >= 0)
        {
            issNext = millis() + (fetchIss() ? ISS_REFRESH_MS : RETRY_MS);
            continue;
        }
        for (int i = 0; i < SUN_SLOTS; i++)
        {
            if ((int32_t)(now - sunNext[i]) >= 0)
            {
                sunNext[i] = millis() + (fetchSun(i) ? SUN_REFRESH_MS : RETRY_MS);
                break;
            }
        }
    }
}

void onWiFiEvent(WiFiEvent_t event, WiFiEventInfo_t info)
{
    if (event == ARDUINO_EVENT_WIFI_STA_GOT_IP)
        Serial.printf("WiFi connected, IP %s\n", WiFi.localIP().toString().c_str());
    else if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED)
        Serial.printf("WiFi disconnected, reason %u\n", info.wifi_sta_disconnected.reason);
}

void startNetwork()
{
    WiFi.onEvent(onWiFiEvent);
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    WiFi.begin(SECRET_WIFI_SSID, SECRET_WIFI_PASSWORD);
    WiFi.setTxPower(WIFI_POWER_8_5dBm);   // Super Mini antenna fix

    // SNTP keeps re-syncing in the background (about once an hour)
    configTzTime(TZ_INFO, "pool.ntp.org", "time.nist.gov", "time.google.com");

    xTaskCreate(netTask, "net", 10240, nullptr, 1, nullptr);
}

// ============================================================
// Pushing the frame buffer. Only the pixels inside a circle are
// sent: the screen is round anyway, and a growing circle gives
// the "iris opening" effect between views.
// ============================================================
static inline int isqrt(int v)
{
    int r = 0;
    for (int bit = 1 << 14; bit; bit >>= 2)
    {
        if (v >= r + bit) { v -= r + bit; r = (r >> 1) + bit; }
        else r >>= 1;
    }
    return r;
}

void pushBand(float radius)
{
    if (radius > 120) radius = 120;
    int r2x4 = (int)(radius * radius * 4);      // work in half-pixels: no floats per row
    display.startWrite();
    for (int y = bandY; y < bandY + BAND_H; y++)
    {
        int dy2 = 2 * y - 239;
        int h2 = r2x4 - dy2 * dy2;
        if (h2 <= 0) continue;
        int hw = isqrt(h2) >> 1;
        int x0 = 120 - hw, x1 = 119 + hw;
        if (x0 < 0) x0 = 0;
        if (x1 > W - 1) x1 = W - 1;
        display.pushImage(x0, y, x1 - x0 + 1, 1, (const lgfx::swap565_t*)&fbuf[(y - bandY) * W + x0]);
    }
    display.endWrite();
}

// ============================================================
// Stars
// ============================================================
const int STAR_COUNT = 120;
Star stars[STAR_COUNT];

void initStars()
{
    uint32_t s = 0x1234ABCD;
    int n = 0;
    while (n < STAR_COUNT)
    {
        s = s * 1664525u + 1013904223u;
        int x = (s >> 8) % W, y = (s >> 16) % W;
        float dx = x - CEN, dy = y - CEN;
        if (dx * dx + dy * dy > 117 * 117) continue;
        s = s * 1664525u + 1013904223u;
        uint32_t b = (s >> 10) & 0xFF;
        b = 80 + (b * b * b) / 95000;           // mostly dim, a few bright
        stars[n++] = { (uint8_t)x, (uint8_t)y, (uint8_t)(b > 255 ? 255 : b), (uint8_t)(s >> 24) };
    }
}

void drawStars(uint32_t ms, int dim = 256)
{
    for (int i = 0; i < STAR_COUNT; i++)
    {
        const Star& st = stars[i];
        if (st.y < bandY - 1 || st.y > bandY + BAND_H) continue;
        // twinkle with a triangle wave (no floating point: this chip has no FPU)
        int ph = ((ms * (1 + (st.phase & 3))) >> 2) + st.phase * 8;
        int tri = (ph & 511) - 256;
        if (tri < 0) tri = -tri;                                  // 0..256
        uint32_t b = ((st.bright * (160 + (tri * 96 >> 8))) >> 8) * dim >> 8;
        uint32_t r = b, g = b, bl = b;
        if (st.phase & 0x40) { r = b * 7 / 8; g = b * 15 / 16; }       // blue-white
        else if (st.phase & 0x80) { bl = b * 3 / 4; g = b * 15 / 16; }  // warm
        addPixel(st.x, st.y, r, g, bl);
        if (st.bright > 190)
        {
            uint32_t q = b / 4;
            addPixel(st.x + 1, st.y, q, q, q);
            addPixel(st.x - 1, st.y, q, q, q);
            addPixel(st.x, st.y + 1, q, q, q);
            addPixel(st.x, st.y - 1, q, q, q);
        }
    }
}

// ============================================================
// Captions: text is drawn once into a small mask, then blended
// over the picture so it can fade in and out.
// ============================================================
const int CAP_W = 216, CAP_H = 50;
const int CAP_X = (W - CAP_W) / 2, CAP_Y = 150;
char capTitle[24] = "", capSub[40] = "";

void setCaption(const char* title, const char* sub)
{
    if (strcmp(title, capTitle) == 0 && strcmp(sub, capSub) == 0) return;
    strlcpy(capTitle, title, sizeof(capTitle));
    strlcpy(capSub, sub, sizeof(capSub));

    cap.fillScreen(0);
    cap.setTextColor(0xFFFFFFu);
    cap.setTextDatum(top_center);
    cap.setFont(&fonts::Font4);
    cap.drawString(title, CAP_W / 2, 3);
    cap.setFont(&fonts::Font2);
    cap.drawString(sub, CAP_W / 2, 31);

    // Turn it into a mask: 255 = text, 1..254 = soft shadow around the text
    uint8_t* m = (uint8_t*)cap.getBuffer();
    for (int i = 0; i < CAP_W * CAP_H; i++)
        if (m[i]) m[i] = 255;
    for (int y = 0; y < CAP_H; y++)
    {
        for (int x = 0; x < CAP_W; x++)
        {
            if (m[y * CAP_W + x] == 255) continue;
            int best = 0;
            for (int dy = -2; dy <= 2; dy++)
            {
                int yy = y + dy;
                if (yy < 0 || yy >= CAP_H) continue;
                for (int dx = -2; dx <= 2; dx++)
                {
                    int xx = x + dx;
                    if (xx < 0 || xx >= CAP_W) continue;
                    if (m[yy * CAP_W + xx] != 255) continue;
                    int d2 = dx * dx + dy * dy;
                    int v = d2 <= 1 ? 200 : d2 <= 2 ? 160 : d2 <= 4 ? 110 : 60;
                    if (v > best) best = v;
                }
            }
            m[y * CAP_W + x] = best;
        }
    }
}

// alpha 0..256
void drawCaption(int alpha)
{
    if (alpha <= 0) return;
    for (int y = 0; y < CAP_H; y++)
    {
        int by = CAP_Y + y - bandY;
        if (by < 0 || by >= BAND_H) continue;
        const uint8_t* m = (const uint8_t*)cap.getBuffer() + y * CAP_W;
        uint16_t* row = &fbuf[by * W + CAP_X];
        // title is white, subtitle a soft sky blue
        uint32_t tr = y < 30 ? 255 : 170, tg = y < 30 ? 255 : 215, tb = 255;
        for (int x = 0; x < CAP_W; x++)
        {
            uint32_t v = *m++;
            if (!v) continue;
            uint32_t r, g, b;
            unpackSw(row[x], r, g, b);
            if (v == 255)
            {
                r += ((int)(tr - r) * alpha) >> 8;
                g += ((int)(tg - g) * alpha) >> 8;
                b += ((int)(tb - b) * alpha) >> 8;
            }
            else
            {
                uint32_t k = 256 - ((v * alpha) >> 8);
                r = (r * k) >> 8; g = (g * k) >> 8; b = (b * k) >> 8;
            }
            row[x] = packSw(r, g, b);
        }
    }
}

// Fade in, hold, fade out
int captionAlpha(uint32_t t, uint32_t inAt, uint32_t outAt)
{
    if (t < inAt || t > outAt + 800) return 0;
    if (t < inAt + 600) return (t - inAt) * 256 / 600;
    if (t > outAt) return 256 - (t - outAt) * 256 / 800;
    return 256;
}

// ============================================================
// Shading tables, filled in once at startup
// ============================================================
struct Shade { uint8_t r, g, b, night; };        // daylight per channel + city-light strength
Shade earthShade[512];                           // indexed by sun angle
const int DEEP_NIGHT = 208;                      // below this index no sunlight is left at all
// How bright the night side is (out of 255), a cool moonlit tint so the
// continents stay readable.
const uint32_t NIGHT_R = 26, NIGHT_G = 36, NIGHT_B = 56;
uint8_t earthHaloLit[512];
uint8_t specTab[256];
uint8_t rimR[256], rimG[256], rimB[256], hazeMul[256];
uint8_t moonLit[512];
uint16_t earthRowStart[EARTH_ROWS], moonRowStart[MOON_ROWS];   // index of each row's first pixel

void initTables()
{
    uint32_t acc = 0;
    for (int i = 0; i < EARTH_ROWS; i++) { earthRowStart[i] = acc; acc += EARTH_ROWN[i]; }
    acc = 0;
    for (int i = 0; i < MOON_ROWS; i++) { moonRowStart[i] = acc; acc += MOON_ROWN[i]; }

    for (int i = 0; i < 512; i++)
    {
        float d = (i - 256) / 255.0f;                  // cos of the sun's angle from overhead
        float diffuse = 0.34f + 0.66f * powf(d > 0 ? d : 0, 0.75f);
        // red light reaches furthest round the edge of night: sunsets
        float r = smooth(-0.17f, 0.13f, d) * diffuse;
        float g = smooth(-0.11f, 0.17f, d) * diffuse;
        float b = smooth(-0.07f, 0.21f, d) * diffuse;
        earthShade[i].r = (uint8_t)(NIGHT_R + (255 - NIGHT_R) * r);
        earthShade[i].g = (uint8_t)(NIGHT_G + (255 - NIGHT_G) * g);
        earthShade[i].b = (uint8_t)(NIGHT_B + (255 - NIGHT_B) * b);
        earthShade[i].night = (uint8_t)(255 * (1 - smooth(-0.14f, 0.02f, d)));
        earthHaloLit[i] = (uint8_t)(12 + 243 * smooth(-0.30f, 0.35f, d));

        float m = smooth(-0.02f, 0.09f, d) * (0.60f + 0.40f * sqrtf(d > 0 ? d : 0));
        moonLit[i] = (uint8_t)(255 * m);
    }
    for (int i = 0; i < 256; i++)
    {
        float x = i / 255.0f;
        float s = 0.95f * powf(x, 140.0f) + 0.22f * powf(x, 18.0f);
        specTab[i] = (uint8_t)(255 * (s > 1 ? 1 : s));
        float f = powf(1 - x, 2.2f);                   // strongest at the limb
        rimR[i] = (uint8_t)(70 * f);
        rimG[i] = (uint8_t)(140 * f);
        rimB[i] = (uint8_t)(250 * f);
        hazeMul[i] = (uint8_t)(255 * (1 - 0.6f * f));
    }
}

// ============================================================
// EARTH
// ============================================================
const float TILT = EARTH_TILT_DEG * DEG_TO_RAD;

const float TILT_COS = cosf(TILT), TILT_SIN = sinf(TILT);
float camCos = 1, camSin = 0;        // set once per frame

// Latitude/longitude -> unit vector fixed to the Earth
void geoToVec(float lat, float lon, float v[3])
{
    float la = lat * DEG_TO_RAD, lo = lon * DEG_TO_RAD;
    v[0] = cosf(la) * cosf(lo);
    v[1] = cosf(la) * sinf(lo);
    v[2] = sinf(la);
}

// Earth-fixed vector -> screen, for the current camera. No trig in here,
// so it's cheap. Returns false if the point is on the far side.
bool projectVec(const float v[3], float scale, float& x, float& y)
{
    float X = v[1] * camCos - v[0] * camSin;
    float Z = v[0] * camCos + v[1] * camSin;
    float Yp = v[2] * TILT_COS - Z * TILT_SIN;
    float Zp = v[2] * TILT_SIN + Z * TILT_COS;
    x = CEN + X * EARTH_R * scale;
    y = CEN - Yp * EARTH_R * scale;
    return Zp > 0.02f;
}

void renderEarth(float camLon, float sunLat, float sunLon, float cloudShift)
{
    // Sun direction in screen space (x right, y up, z toward the viewer)
    float rel = (sunLon - camLon) * DEG_TO_RAD, dec = sunLat * DEG_TO_RAD;
    float X = cosf(dec) * sinf(rel), Y = sinf(dec), Z = cosf(dec) * cosf(rel);
    float sx = X, sy = Y * cosf(TILT) - Z * sinf(TILT), sz = Y * sinf(TILT) + Z * cosf(TILT);

    // Fixed-point dot product: (2x-239, 2y-239, nz*255) . a  >> 16  gives -255..255
    const float k = 255.0f * 65536.0f / (2.0f * EARTH_R);
    int32_t ax = (int32_t)(sx * k), ay = (int32_t)(-sy * k), az = (int32_t)(sz * 65536.0f);

    // Half-way vector between the sun and the viewer, for the ocean glint
    float hx = sx, hy = sy, hz = sz + 1;
    float hl = sqrtf(hx * hx + hy * hy + hz * hz);
    bool glint = hl > 0.3f;
    if (!glint) hl = 1;
    int32_t bx = (int32_t)(hx / hl * k), by = (int32_t)(-hy / hl * k), bz = (int32_t)(hz / hl * 65536.0f);

    uint32_t cam16 = (uint32_t)(int32_t)lroundf(camLon / 360.0f * 65536.0f) + 32768u;
    uint32_t cloud16 = (uint32_t)(int32_t)lroundf(cloudShift / 360.0f * 65536.0f);

    for (int row = 0; row < EARTH_ROWS; row++)
    {
        int y = EARTH_Y0 + row;
        if (y < bandY || y >= bandY + BAND_H) continue;
        int x0 = EARTH_ROWX[row], n = EARTH_ROWN[row];
        uint32_t first = earthRowStart[row];
        const uint16_t* dl = EARTH_DLON + first;
        const uint16_t* vv = EARTH_V + first;
        const uint8_t* nzp = EARTH_NZ + first;
        const uint8_t* cvp = EARTH_COV + first;
        uint16_t* out = &fbuf[(y - bandY) * W + x0];
        int32_t py2 = 2 * y - 239;
        int32_t accA = py2 * ay + (2 * x0 - 239) * ax;
        int32_t accB = py2 * by + (2 * x0 - 239) * bx;

        for (int i = 0; i < n; i++, accA += 2 * ax, accB += 2 * bx)
        {
            uint32_t nz = *nzp++;
            uint32_t lon = (cam16 + *dl++) & 0xFFFF;
            uint32_t v = *vv++;
            uint32_t cov = *cvp++;

            uint32_t t = ((v * TEX_H) >> 16) * TEX_W + ((lon * TEX_W) >> 16);
            uint32_t a = TEX_EARTH_AUX[t];
            uint32_t cl = TEX_CLOUDS[((v * CLOUD_H) >> 16) * CLOUD_W + ((((lon + cloud16) & 0xFFFF) * CLOUD_W) >> 16)];
            uint32_t L = a & 0x7F;

            int32_t idx = ((accA + (int32_t)nz * az) >> 16) + 256;
            uint32_t r, g, b;

            if (idx < DEEP_NIGHT)
            {
                // Deep night (nearly half the globe): the surface by moonlight
                // plus city lights. Skips all the sun maths.
                uint32_t c = TEX_EARTH_DAY[t];
                r = (c >> 8) & 0xF8; g = (c >> 3) & 0xFC; b = (c << 3) & 0xF8;
                r += ((255 - r) * cl) >> 8;
                g += ((255 - g) * cl) >> 8;
                b += ((255 - b) * cl) >> 8;
                r = (r * NIGHT_R) >> 8; g = (g * NIGHT_G) >> 8; b = (b * NIGHT_B) >> 8;
                if (L)
                {
                    uint32_t e = (L * 2 * (255 - cl)) >> 8;
                    r += e; g += (e * 205) >> 8; b += (e * 120) >> 8;
                    if (r > 255) r = 255;
                    if (g > 255) g = 255;
                    if (b > 255) b = 255;
                }
            }
            else
            {
                if (idx > 511) idx = 511;
                const Shade sh = earthShade[idx];
                uint32_t c = TEX_EARTH_DAY[t];

                // surface colour with clouds on top
                r = (c >> 8) & 0xF8; g = (c >> 3) & 0xFC; b = (c << 3) & 0xF8;
                r += ((255 - r) * cl) >> 8;
                g += ((255 - g) * cl) >> 8;
                b += ((255 - b) * cl) >> 8;

                // sunlight, then atmosphere (haze toward the limb)
                uint32_t wb = sh.b;
                uint32_t hz8 = hazeMul[nz];
                r = ((r * sh.r * hz8) >> 16) + ((rimR[nz] * wb) >> 8);
                g = ((g * sh.g * hz8) >> 16) + ((rimG[nz] * wb) >> 8);
                b = ((b * wb * hz8) >> 16) + ((rimB[nz] * wb) >> 8);

                if ((a & 0x80) && glint)
                {
                    // water: sun glint
                    int32_t nh = (accB + (int32_t)nz * bz) >> 16;
                    if (nh > 150)
                    {
                        if (nh > 255) nh = 255;
                        uint32_t s = (specTab[nh] * (255 - cl) * wb) >> 16;
                        r += s; g += s; b += (s * 230) >> 8;
                    }
                }
                if (L && sh.night)
                {
                    uint32_t e = (L * 2 * sh.night * (255 - cl)) >> 16;
                    r += e; g += (e * 205) >> 8; b += (e * 120) >> 8;
                }
                if (r > 255) r = 255;
                if (g > 255) g = 255;
                if (b > 255) b = 255;
            }

            if (cov != 255) { r = (r * cov) >> 8; g = (g * cov) >> 8; b = (b * cov) >> 8; }
            *out++ = packSw(r, g, b);
        }
    }

    // Atmosphere glow just outside the limb, brightest on the sunlit side
    int32_t gx = (int32_t)(sx * 255), gy = (int32_t)(-sy * 255);
    const uint8_t* h = EARTH_HALO;
    for (int i = 0; i < EARTH_HALO_COUNT; i++, h += 5)
    {
        int32_t nd = ((int8_t)h[3] * gx + (int8_t)h[4] * gy) >> 7;
        int32_t idx = nd + 256;
        if (idx < 0) idx = 0;
        if (idx > 511) idx = 511;
        uint32_t s = (h[2] * earthHaloLit[idx]) >> 8;
        addPixel(h[0], h[1], (s * 70) >> 8, (s * 140) >> 8, (s * 255) >> 8);
    }
}

float earthCamStart = 0;
bool forceDraw = false;      // a screenshot was asked for: draw even if nothing changed

// Screen row -> row inside the band being drawn (for LovyanGFX drawing calls)
static inline int BY(float y) { return (int)lroundf(y) - bandY; }

const int ISS_TRAIL = 30;

bool sceneEarth(uint32_t t, uint32_t ms)
{
    static float sunLat = 0, sunLon = 0, sunEcl = 0, camLon = 0, cloudDrift = 0;
    static uint32_t sunAt = 0;
    static double now = 0;
    static bool homeVis = false, issVis = false, issKnown = false;
    static float homeX, homeY, issX, issY;
    static int16_t trailX[ISS_TRAIL], trailY[ISS_TRAIL];
    static float homeVec[3], trailVec[ISS_TRAIL][3];
    static bool homeReady = false;
    static double trailNewest = 0, trailFix = 0;

    if (bandY == 0)
    {
        // Work out everything once per frame, then draw it in both bands
        now = nowUnix();
        if (sunAt == 0 || ms - sunAt > 1000)
        {
            sunPosition(now, sunLat, sunLon, sunEcl);
            sunAt = ms ? ms : 1;
        }
        camLon = wrap180(earthCamStart - EARTH_SPIN_DEG_PER_SEC * t * 0.001f);
        camCos = cosf(camLon * DEG_TO_RAD);
        camSin = sinf(camLon * DEG_TO_RAD);
        cloudDrift = fmodf(ms * 0.0004f, 360.0f);

        if (!homeReady) { geoToVec(HOME_LAT, HOME_LON, homeVec); homeReady = true; }
        homeVis = SHOW_HOME && projectVec(homeVec, 1.0f, homeX, homeY);

        // International Space Station with the path it has just flown
        xSemaphoreTake(dataLock, portMAX_DELAY);
        IssOrbit o = iss;
        xSemaphoreGive(dataLock);
        issKnown = o.valid && millis() - o.fetchedMs < 20 * 60000;
        if (issKnown)
        {
            double rt = now - timeOffset;      // the station follows real time
            float lat, lon, x, y;

            // The trail is a dot every 20 s. The dots are fixed to the ground,
            // so they are worked out once and only one new dot is added per step.
            double newest = floor(rt / 20.0) * 20.0;
            if (newest != trailNewest || o.t0 != trailFix)
            {
                bool oneStep = (newest - trailNewest == 20.0) && o.t0 == trailFix;
                if (oneStep)
                    memmove(trailVec[1], trailVec[0], sizeof(trailVec[0]) * (ISS_TRAIL - 1));
                for (int k = 0; k < (oneStep ? 1 : ISS_TRAIL); k++)
                {
                    issAt(o, newest - k * 20.0, lat, lon);
                    geoToVec(lat, lon, trailVec[k]);
                }
                trailNewest = newest;
                trailFix = o.t0;
            }
            for (int k = 0; k < ISS_TRAIL; k++)
            {
                bool vis = projectVec(trailVec[k], 1.04f, x, y);
                trailX[k] = vis ? (int16_t)lroundf(x) : -1;
                trailY[k] = (int16_t)lroundf(y);
            }
            float v[3];
            issAt(o, rt, lat, lon);
            geoToVec(lat, lon, v);
            issVis = projectVec(v, 1.04f, issX, issY);
        }

        char clock[12], sub[40];
        formatClock(now, clock, sizeof(clock));
        snprintf(sub, sizeof(sub), "right now - %s", clock);
        setCaption("EARTH", sub);
    }

    clearBand();
    drawStars(ms);
    renderEarth(camLon, sunLat, sunLon, cloudDrift);

    if (homeVis)
    {
        fb.fillSmoothCircle(homeX, BY(homeY), 2, C(255, 255, 255));
        fb.fillSmoothCircle(homeX, BY(homeY), 1, C(255, 70, 110));
    }
    if (issKnown)
    {
        for (int k = ISS_TRAIL - 1; k >= 0; k--)
        {
            if (trailX[k] < 0) continue;
            uint32_t f = 150 - k * 4;
            addPixel(trailX[k], trailY[k], f / 2, f, f);
        }
        if (issVis)
        {
            float pulse = (ms % 1500) / 1500.0f;
            uint8_t ring = (uint8_t)(200 * (1 - pulse));
            fb.drawCircle(issX, BY(issY), 3 + pulse * 6, C(ring / 2, ring, ring));
            fb.fillSmoothCircle(issX, BY(issY), 2, C(255, 255, 255));
            fb.setFont(&fonts::Font0);
            fb.setTextDatum(middle_left);
            fb.setTextColor(C(0, 20, 40));
            fb.drawString("ISS", issX + 8, BY(issY) + 1);
            fb.setTextColor(C(200, 255, 255));
            fb.drawString("ISS", issX + 7, BY(issY));
        }
    }

    drawCaption(captionAlpha(t, 700, 6000));
    return true;
}

// ============================================================
// MOON
// ============================================================
void renderMoon(float elong, float fraction, float libration)
{
    // Light direction as seen from Earth: behind the Moon at new, behind us at full
    float e = elong * DEG_TO_RAD;
    float sx = sinf(e), sz = -cosf(e);
    const float k = 255.0f * 65536.0f / (2.0f * MOON_R);
    int32_t ax = (int32_t)(sx * k), az = (int32_t)(sz * 65536.0f);
    uint32_t cam16 = (uint32_t)(int32_t)lroundf(libration / 360.0f * 65536.0f) + 32768u;
    uint32_t earthshine = (uint32_t)(14 * (1 - fraction)) + 3;     // brighter near new moon
    bool south = HOME_LAT < 0;

    for (int row = 0; row < MOON_ROWS; row++)
    {
        int y = MOON_Y0 + row;
        int outY = (south ? 239 - y : y) - bandY;
        if (outY < 0 || outY >= BAND_H) continue;
        int x0 = MOON_ROWX[row], n = MOON_ROWN[row];
        uint32_t first = moonRowStart[row];
        const uint16_t* dl = MOON_DLON + first;
        const uint16_t* vv = MOON_V + first;
        const uint8_t* nzp = MOON_NZ + first;
        const uint8_t* cvp = MOON_COV + first;
        int32_t acc = (2 * x0 - 239) * ax;
        for (int i = 0; i < n; i++, acc += 2 * ax)
        {
            uint32_t nz = *nzp++;
            uint32_t lon = (cam16 + *dl++) & 0xFFFF;
            uint32_t v = *vv++;
            uint32_t cov = *cvp++;
            uint32_t m = TEX_MOON[((v * TEX_H) >> 16) * TEX_W + ((lon * TEX_W) >> 16)];

            int32_t idx = ((acc + (int32_t)nz * az) >> 16) + 256;
            if (idx < 0) idx = 0;
            if (idx > 511) idx = 511;
            uint32_t lit = moonLit[idx];

            uint32_t r = (m * lit) >> 8;
            uint32_t g = (r * 248) >> 8;
            uint32_t b = (r * 232) >> 8;
            uint32_t es = (m * earthshine) >> 8;
            r += (es * 180) >> 8; g += (es * 210) >> 8; b += es;
            if (r > 255) r = 255;
            if (cov != 255) { r = (r * cov) >> 8; g = (g * cov) >> 8; b = (b * cov) >> 8; }

            int px = south ? 239 - (x0 + i) : x0 + i;
            fbuf[outY * W + px] = packSw(r, g, b);
        }
    }
}

bool sceneMoon(uint32_t t, uint32_t ms)
{
    static float elong = 0, fraction = 0, libration = 0;
    if (bandY == 0)
    {
        static uint32_t phaseAt = 0;
        if (phaseAt == 0 || ms - phaseAt > 1000)
        {
            moonPhase(nowUnix(), elong, fraction);
            phaseAt = ms ? ms : 1;
        }
        libration = 5.0f * sinf(t * 0.0005f);
        char sub[40];
        snprintf(sub, sizeof(sub), "%s  %d%%", phaseName(elong), (int)lroundf(fraction * 100));
        setCaption("MOON", sub);
    }

    clearBand();
    drawStars(ms);
    renderMoon(elong, fraction, libration);
    drawCaption(captionAlpha(t, 700, 6500));
    return true;
}

// ============================================================
// SUN
// ============================================================
int sunOrder[SUN_SLOTS];
int sunCount = 0;
int sunShown = -1;
bool sunClean[2] = { false, false };   // band already on screen with no caption on it
uint32_t irisStart = 0;

int countSunShots()
{
    int n = 0;
    xSemaphoreTake(dataLock, portMAX_DELAY);
    for (int i = 0; i < SUN_SLOTS; i++)
        if (sunShots[i].valid) sunOrder[n++] = i;
    xSemaphoreGive(dataLock);
    return n;
}

// The photo doesn't move, so a band is only redrawn while something is
// changing: the iris opening, or the caption fading over the lower half.
bool sceneSun(uint32_t t, uint32_t ms)
{
    int which = t / SUN_MS;
    if (which >= sunCount) which = sunCount - 1;
    int slot = sunOrder[which];
    uint32_t lt = t - which * SUN_MS;
    int band = bandY / BAND_H;

    if (bandY == 0 && which != sunShown)
    {
        sunShown = which;
        sunClean[0] = sunClean[1] = false;
        if (which > 0) irisStart = ms;
    }

    int alpha = band == 1 ? captionAlpha(lt, 700, 5200) : 0;
    bool opening = ms - irisStart < 1100;
    if (!forceDraw && !opening && alpha == 0 && sunClean[band]) return false;

    xSemaphoreTake(dataLock, portMAX_DELAY);
    SunShot shot = sunShots[slot];
    xSemaphoreGive(dataLock);
    clearBand();
    fb.drawJpg(sunMap + shot.offset, shot.len, 0, 0, W, BAND_H, 8, 8 + bandY);
    time_t taken = shot.taken;
    sunClean[band] = (alpha == 0) && !opening;

    if (band == 1)
    {
        char sub[40];
        long age = taken ? (long)((realUnix() - taken) / 60) : -1;
        if (age >= 0 && age < 600)
            snprintf(sub, sizeof(sub), "%s - %ld min ago", SUN_LABELS[slot], age);
        else
            snprintf(sub, sizeof(sub), "%s", SUN_LABELS[slot]);
        setCaption("THE SUN", sub);
        drawCaption(alpha);
    }
    return true;
}

// ============================================================
// SOLAR SYSTEM
// ============================================================
static inline float orbitRadius(int i) { return 21.0f + 12.7f * i; }

bool sceneOrrery(uint32_t t, uint32_t ms)
{
    const float SWEEP_MS = 6500.0f;
    static float lon[8];

    if (bandY == 0)
    {
        double now = nowUnix();
        float f = easeOut(t / SWEEP_MS);
        double sim = now - 365.25 * 86400.0 * (1.0 - f);     // rewind a year, then catch up
        for (int i = 0; i < 8; i++) lon[i] = planetLongitude(i, sim);

        char sub[40];
        time_t s = (time_t)sim;
        struct tm tmv;
        localtime_r(&s, &tmv);
        snprintf(sub, sizeof(sub), "%s%d %s %d", t >= SWEEP_MS ? "today, " : "", tmv.tm_mday,
                 MONTH_NAMES[tmv.tm_mon], tmv.tm_year + 1900);
        setCaption("SOLAR SYSTEM", sub);
    }

    clearBand();
    drawStars(ms, 110);

    for (int i = 0; i < 8; i++)
        fb.drawCircle(120, BY(120), orbitRadius(i), C(26, 34, 62));

    // Sun
    fb.fillSmoothCircle(120, BY(120), 13, C(50, 22, 0));
    fb.fillSmoothCircle(120, BY(120), 10, C(130, 70, 5));
    fb.fillSmoothCircle(120, BY(120), 7, C(255, 190, 50));
    fb.fillSmoothCircle(120, BY(120), 4, C(255, 245, 200));

    int labelAlpha = t > 7000 ? min(255, (int)(t - 7000) / 4) : 0;

    for (int i = 0; i < 8; i++)
    {
        const Planet& p = PLANETS[i];
        float r = orbitRadius(i);

        // Trail: the stretch of orbit covered in the last 40 days
        float span = (float)(p.Ldot / 36525.0) * 40.0f;
        if (span > 300) span = 300;
        if (span < 2.5f) span = 2.5f;
        int pts = (int)(span * DEG_TO_RAD * r / 1.1f) + 2;
        float a = lon[i] * DEG_TO_RAD;
        float ca = cosf(a), sa = sinf(a);
        float x = 120 + r * ca, y = 120 - r * sa;
        float step = span / pts * DEG_TO_RAD;
        float cs = cosf(step), ss = sinf(step);
        float tc = ca, ts = sa;
        for (int j = 1; j <= pts; j++)
        {
            float nc = tc * cs + ts * ss, ns = ts * cs - tc * ss;     // rotate back one step
            tc = nc; ts = ns;
            int k = 256 - j * 256 / (pts + 1);
            uint32_t s = (150 * k * k) >> 16;
            addPixel((int)(120.5f + r * tc), (int)(120.5f - r * ts),
                     (p.r * s) >> 8, (p.g * s) >> 8, (p.b * s) >> 8);
        }

        if (i == 5)
            fb.drawEllipse(x, BY(y), 8, 3, C(200, 180, 130));       // Saturn's rings
        if (i == 2)
        {
            float pulse = (ms % 1800) / 1800.0f;
            uint8_t v = (uint8_t)(170 * (1 - pulse));
            fb.drawCircle(x, BY(y), 4 + pulse * 7, C(v / 3, v * 2 / 3, v));
        }
        fb.fillSmoothCircle(x, BY(y), p.size, C(p.r, p.g, p.b));

        if (labelAlpha > 0)
        {
            uint32_t k = labelAlpha * 170 / 255;
            fb.setFont(&fonts::Font0);
            fb.setTextColor(C((p.r * k) >> 8, (p.g * k) >> 8, (p.b * k) >> 8));
            // put the name on the side facing away from the sun
            bool right = ca >= 0;
            if (i >= 5) right = !right;
            fb.setTextDatum(right ? middle_left : middle_right);
            fb.drawString(p.name, x + (right ? p.size + 4 : -p.size - 4), BY(y) + ((sa >= 0) != (i >= 5) ? -5 : 6));
        }
    }

    drawCaption(captionAlpha(t, 300, 8000));
    return true;
}

// ============================================================
// Waiting-for-time screen
// ============================================================
void drawWaiting(const char* msg)
{
    uint32_t ms = millis();
    float a = ms * 0.003f;
    for (bandY = 0; bandY < W; bandY += BAND_H)
    {
        clearBand();
        drawStars(ms);
        // a little orbiting dot
        fb.drawCircle(120, BY(120), 96, C(26, 34, 62));
        fb.fillSmoothCircle(120 + 96 * cosf(a), BY(120 + 96 * sinf(a)), 4, C(120, 200, 255));
        fb.setTextDatum(middle_center);
        fb.setFont(&fonts::Font4);
        fb.setTextColor(C(255, 255, 255));
        fb.drawString("PORTHOLE", 120, BY(108));
        fb.setFont(&fonts::Font2);
        fb.setTextColor(C(170, 215, 255));
        fb.drawString(msg, 120, BY(138));
        pushBand(120);
    }
    bandY = 0;
}

// ============================================================
// Serial test hooks:  s = screenshot, n = next view, 0-3 = jump
// to a view, i = info, v = flip colour inversion,
// T<seconds> = shift the clock for testing
// ============================================================
int scene = SC_EARTH;
uint32_t sceneStart = 0;
bool sceneFresh = true;
int jumpTo = -1;
bool shotPending = false;
bool inverted = INVERT_COLORS;
uint32_t frameCount = 0, frameTimeSum = 0, pushTimeSum = 0;

// Sends the band that was just drawn, as hex
void sendBand()
{
    static const char hex[] = "0123456789abcdef";
    static char line[W * 4 + 2];
    for (int y = 0; y < BAND_H; y++)
    {
        char* p = line;
        for (int x = 0; x < W; x++)
        {
            uint16_t v = fbuf[y * W + x];
            uint16_t c = (v >> 8) | (v << 8);
            *p++ = hex[c >> 12]; *p++ = hex[(c >> 8) & 15]; *p++ = hex[(c >> 4) & 15]; *p++ = hex[c & 15];
        }
        *p++ = '\n';
        Serial.write((const uint8_t*)line, p - line);
    }
}

void printInfo()
{
    double now = nowUnix();
    float sLat, sLon, sEcl, elong, frac;
    sunPosition(now, sLat, sLon, sEcl);
    moonPhase(now, elong, frac);
    Serial.printf("INFO unix %.0f offset %.0f scene %d t %lu\n", now, timeOffset, scene, millis() - sceneStart);
    Serial.printf("INFO subsolar lat %.3f lon %.3f, sun ecliptic lon %.3f\n", sLat, sLon, sEcl);
    Serial.printf("INFO moon elongation %.2f, lit %.1f%%, %s\n", elong, frac * 100, phaseName(elong));
    for (int i = 0; i < 8; i++)
        Serial.printf("INFO %s heliocentric lon %.2f\n", PLANETS[i].name,
                      (float)wrap360d(planetLongitude(i, now)));
    if (iss.valid)
    {
        float lat, lon;
        issAt(iss, now - timeOffset, lat, lon);
        Serial.printf("INFO ISS model %.2f, %.2f (fix %lu s old)\n", lat, lon, (millis() - iss.fetchedMs) / 1000);
    }
    Serial.printf("INFO sun shots %d, avg frame %lu ms (of which screen push %lu ms)\n", countSunShots(),
                  frameCount ? frameTimeSum / frameCount : 0, frameCount ? pushTimeSum / frameCount : 0);
    Serial.printf("INFO free heap %u, min free %u, largest block %u, wifi %d\n",
                  ESP.getFreeHeap(), ESP.getMinFreeHeap(), ESP.getMaxAllocHeap(), (int)WiFi.status());
}

// Times the pieces of the Earth view (serial command b)
void benchmark()
{
    uint32_t t0 = micros();
    for (bandY = 0; bandY < W; bandY += BAND_H) renderEarth(-60, -22, 125, 10);
    uint32_t tEarth = micros() - t0;

    t0 = micros();
    uint32_t sum = 0;
    for (int i = 0; i < EARTH_PIXELS; i++) sum += EARTH_DLON[i] + EARTH_V[i] + EARTH_NZ[i] + EARTH_COV[i];
    uint32_t tLut = micros() - t0;

    t0 = micros();
    for (int i = 0; i < EARTH_PIXELS; i++)
    {
        uint32_t lon = (EARTH_DLON[i] + 20000u) & 0xFFFF, v = EARTH_V[i];
        uint32_t t = ((v * TEX_H) >> 16) * TEX_W + ((lon * TEX_W) >> 16);
        sum += TEX_EARTH_DAY[t] + TEX_EARTH_AUX[t]
             + TEX_CLOUDS[((v * CLOUD_H) >> 16) * CLOUD_W + ((lon * CLOUD_W) >> 16)];
    }
    uint32_t tTex = micros() - t0;

    t0 = micros();
    for (bandY = 0; bandY < W; bandY += BAND_H) drawStars(1234);
    uint32_t tStars = micros() - t0;

    t0 = micros();
    for (bandY = 0; bandY < W; bandY += BAND_H) pushBand(120);
    uint32_t tPush = micros() - t0;
    bandY = 0;

    Serial.printf("BENCH earth %lu us, lut only %lu, lut+textures %lu, stars %lu, push %lu (%lu)\n",
                  tEarth, tLut, tTex, tStars, tPush, sum);
}

void handleSerial()
{
    while (Serial.available())
    {
        int ch = Serial.read();
        if (ch == 's') shotPending = true;
        else if (ch == 'n') jumpTo = (scene + 1) % SC_COUNT;
        else if (ch >= '0' && ch < '0' + SC_COUNT) jumpTo = ch - '0';
        else if (ch == 'i') printInfo();
        else if (ch == 'b') benchmark();
        else if (ch == 'v')
        {
            inverted = !inverted;
            display.invertDisplay(inverted);
            Serial.printf("inversion %s\n", inverted ? "on" : "off");
        }
        else if (ch == 'T')
        {
            timeOffset = Serial.parseFloat();
            Serial.printf("time offset now %.0f s\n", timeOffset);
        }
    }
}

// ============================================================
// Setup / loop
// ============================================================
uint32_t sceneLength(int s)
{
    switch (s)
    {
        case SC_EARTH:  return EARTH_MS;
        case SC_MOON:   return MOON_MS;
        case SC_SUN:    return SUN_MS * sunCount;
        default:        return ORRERY_MS;
    }
}

void startScene(int s)
{
    if (s == SC_SUN)
    {
        sunCount = countSunShots();
        if (sunCount == 0) s = SC_ORRERY;      // no photos yet: skip
        sunShown = -1;
    }
    if (s == SC_EARTH) earthCamStart = HOME_LON + 35.0f;
    scene = s;
    sceneStart = millis();
    irisStart = sceneStart;
    capTitle[0] = 0;                           // force the caption to redraw
    Serial.printf("Scene %d\n", scene);
}

void setup()
{
    Serial.begin(115200);
    delay(300);
    Serial.println("\n=== Porthole ===");

    pinMode(BUTTON_PIN, INPUT_PULLUP);
    dataLock = xSemaphoreCreateMutex();

    display.init();
    display.setRotation(0);
    display.fillScreen(0);

    fb.setBuffer(frameMemory, W, BAND_H, 16);
    cap.setColorDepth(8);
    cap.createSprite(CAP_W, CAP_H);

    initStars();
    initTables();
    initSunStore();
    Serial.printf("Free heap after buffers: %u\n", ESP.getFreeHeap());

    startNetwork();
}

void loop()
{
    handleSerial();

    if (!timeValid())
    {
        drawWaiting(WiFi.status() == WL_CONNECTED ? "asking for the time" : "finding WiFi");
        delay(20);
        return;
    }

    uint32_t ms = millis();
    if (sceneFresh)
    {
        sceneFresh = false;
        startScene(SC_EARTH);
        ms = millis();
    }

    // BOOT button: next view
    static bool wasDown = false;
    bool down = digitalRead(BUTTON_PIN) == LOW;
    if (down && !wasDown) jumpTo = (scene + 1) % SC_COUNT;
    wasDown = down;

    if (jumpTo >= 0)
    {
        startScene(jumpTo);
        jumpTo = -1;
        ms = millis();
    }
    else if (ms - sceneStart >= sceneLength(scene))
    {
        startScene((scene + 1) % SC_COUNT);
        ms = millis();
    }

    uint32_t t = ms - sceneStart;

    // Iris: the new view opens out from the middle over the old one
    uint32_t it = ms - irisStart;
    float radius = it < 900 ? 4 + 116 * easeOut(it / 900.0f) : 120;

    bool shot = shotPending;
    shotPending = false;
    forceDraw = shot;
    if (shot) Serial.println("SHOT 240 240");

    for (bandY = 0; bandY < W; bandY += BAND_H)
    {
        bool drew;
        switch (scene)
        {
            case SC_EARTH:  drew = sceneEarth(t, ms);  break;
            case SC_MOON:   drew = sceneMoon(t, ms);   break;
            case SC_SUN:    drew = sceneSun(t, ms);    break;
            default:        drew = sceneOrrery(t, ms); break;
        }
        if (drew)
        {
            uint32_t p0 = millis();
            pushBand(radius);
            pushTimeSum += millis() - p0;
        }
        if (shot) sendBand();
    }
    bandY = 0;
    if (shot) Serial.println("END");

    frameTimeSum += millis() - ms;
    frameCount++;
    if (frameCount >= 100) { frameCount = 0; frameTimeSum = 0; pushTimeSum = 0; }

    delay(2);
}
