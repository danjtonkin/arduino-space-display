// Step 2 of the asset pipeline: raw BGR textures -> C arrays + sphere lookup tables.
//   node tools/gen_assets.js <raw folder> <sketch folder> [preview folder]
const fs = require('fs');
const path = require('path');
const { encodePNG } = require('./png');

const [rawDir, outDir, previewDir] = process.argv.slice(2);
if (!rawDir || !outDir) {
    console.error('usage: node gen_assets.js <raw folder> <sketch folder> [preview folder]');
    process.exit(1);
}

// ---------- geometry shared with the sketch ----------
const SCREEN = 240;
const CENTER = 119.5;          // centre of a 240 px wide screen
const EARTH_R = 106;
const EARTH_TILT_DEG = 14;     // north pole tipped toward the viewer
const MOON_R = 99;
const HALO_PX = 10;

const TEX_W = 768, TEX_H = 384;
const CLOUD_W = 512, CLOUD_H = 256;

const clamp = (v, a, b) => Math.min(b, Math.max(a, v));

function loadBGR(name, w, h) {
    const buf = fs.readFileSync(path.join(rawDir, `${name}.${w}x${h}.bgr`));
    if (buf.length !== w * h * 3) throw new Error(`bad size for ${name}`);
    return buf;
}

function preview(name, w, h, rgb) {
    if (!previewDir) return;
    fs.mkdirSync(previewDir, { recursive: true });
    fs.writeFileSync(path.join(previewDir, name + '.png'), encodePNG(w, h, rgb));
}

function cArray(type, name, values, perLine = 24) {
    const parts = [`const ${type} ${name}[${values.length}] = {\n`];
    for (let i = 0; i < values.length; i += perLine) {
        parts.push(Array.prototype.join.call(values.subarray(i, Math.min(values.length, i + perLine)), ','));
        parts.push(',\n');
    }
    parts.push('};\n\n');
    return parts.join('');
}

// ---------- Earth day texture + water mask ----------
const dayRaw = loadBGR('day', TEX_W, TEX_H);
const day565 = new Uint16Array(TEX_W * TEX_H);
const water = new Uint8Array(TEX_W * TEX_H);
{
    const pv = new Uint8Array(TEX_W * TEX_H * 3);
    const pw = new Uint8Array(TEX_W * TEX_H * 3);
    for (let i = 0; i < TEX_W * TEX_H; i++) {
        let b = dayRaw[i * 3] / 255, g = dayRaw[i * 3 + 1] / 255, r = dayRaw[i * 3 + 2] / 255;
        const isWater = (b > r * 1.35 + 0.03) && (b > g * 1.02);
        water[i] = isWater ? 1 : 0;
        // Blue Marble is quite dark: lift it and add a little saturation
        r = Math.pow(r, 0.78); g = Math.pow(g, 0.78); b = Math.pow(b, 0.78);
        const lum = 0.3 * r + 0.59 * g + 0.11 * b;
        const sat = 1.25;
        r = clamp(lum + (r - lum) * sat, 0, 1);
        g = clamp(lum + (g - lum) * sat, 0, 1);
        b = clamp(lum + (b - lum) * sat, 0, 1);
        if (isWater) { r *= 0.9; g *= 0.97; b = clamp(b * 1.15 + 0.03, 0, 1); }
        const R = Math.round(r * 31), G = Math.round(g * 63), B = Math.round(b * 31);
        day565[i] = (R << 11) | (G << 5) | B;
        pv[i * 3] = R * 255 / 31; pv[i * 3 + 1] = G * 255 / 63; pv[i * 3 + 2] = B * 255 / 31;
        pw[i * 3] = pw[i * 3 + 1] = pw[i * 3 + 2] = isWater ? 255 : 0;
    }
    preview('day', TEX_W, TEX_H, pv);
    preview('water', TEX_W, TEX_H, pw);
}

// ---------- Earth aux texture: bit 7 = water, bits 0-6 = city lights ----------
const nightRaw = loadBGR('night', TEX_W, TEX_H);
const aux = new Uint8Array(TEX_W * TEX_H);
{
    const pv = new Uint8Array(TEX_W * TEX_H * 3);
    for (let i = 0; i < TEX_W * TEX_H; i++) {
        const b = nightRaw[i * 3] / 255, g = nightRaw[i * 3 + 1] / 255, r = nightRaw[i * 3 + 2] / 255;
        // lights are warm (red/green above blue); background is blue-ish
        let l = Math.max(r, g) - 0.75 * b - 0.012;
        l = clamp(l / 0.38, 0, 1);
        l = Math.pow(l, 0.5);
        const L = Math.round(l * 127);
        aux[i] = (water[i] ? 0x80 : 0) | L;
        pv[i * 3] = pv[i * 3 + 1] = pv[i * 3 + 2] = L * 2;
    }
    preview('lights', TEX_W, TEX_H, pv);
}

// ---------- Clouds ----------
const cloudRaw = loadBGR('clouds', CLOUD_W, CLOUD_H);
const clouds = new Uint8Array(CLOUD_W * CLOUD_H);
{
    const pv = new Uint8Array(CLOUD_W * CLOUD_H * 3);
    for (let i = 0; i < CLOUD_W * CLOUD_H; i++) {
        let c = (cloudRaw[i * 3] + cloudRaw[i * 3 + 1] + cloudRaw[i * 3 + 2]) / 765;
        c = clamp((c - 0.06) * 1.2, 0, 1);
        clouds[i] = Math.round(c * 255);
        pv[i * 3] = pv[i * 3 + 1] = pv[i * 3 + 2] = clouds[i];
    }
    preview('clouds', CLOUD_W, CLOUD_H, pv);
}

// ---------- Moon ----------
const moonRaw = loadBGR('moon', TEX_W, TEX_H);
const moon = new Uint8Array(TEX_W * TEX_H);
{
    const pv = new Uint8Array(TEX_W * TEX_H * 3);
    for (let i = 0; i < TEX_W * TEX_H; i++) {
        let c = (0.11 * moonRaw[i * 3] + 0.59 * moonRaw[i * 3 + 1] + 0.3 * moonRaw[i * 3 + 2]) / 255;
        c = clamp((c - 0.08) * 1.55, 0, 1);          // stretch contrast: maria vs highlands
        c = Math.pow(c, 0.9);
        moon[i] = Math.round(c * 255);
        pv[i * 3] = pv[i * 3 + 1] = pv[i * 3 + 2] = moon[i];
    }
    preview('moon', TEX_W, TEX_H, pv);
}

// ---------- Sphere lookup tables ----------
// For every screen pixel inside the disc: where on the sphere it lands
// (longitude offset from the view centre, and texture row), the z part of
// the surface normal, and edge coverage for anti-aliasing.
function sphereLUT(R, tiltDeg) {
    const tilt = tiltDeg * Math.PI / 180;
    const ct = Math.cos(tilt), st = Math.sin(tilt);
    const rowY = [], rowX = [], rowN = [];
    const dlon = [], v = [], nz = [], cov = [];
    for (let y = 0; y < SCREEN; y++) {
        const dy = y - CENTER;
        let x0 = -1, n = 0;
        for (let x = 0; x < SCREEN; x++) {
            const dx = x - CENTER;
            const d = Math.hypot(dx, dy);
            if (d >= R + 0.5) continue;
            if (x0 < 0) x0 = x;
            n++;
            let X = dx / R, Yp = -dy / R;
            const m = Math.hypot(X, Yp);
            if (m > 0.9999) { X *= 0.9999 / m; Yp *= 0.9999 / m; }
            const Zp = Math.sqrt(Math.max(0, 1 - X * X - Yp * Yp));
            const Y = Yp * ct + Zp * st;
            const Z = -Yp * st + Zp * ct;
            const lat = Math.asin(clamp(Y, -1, 1));
            const dl = Math.atan2(X, Z);
            dlon.push(Math.round(dl / (2 * Math.PI) * 65536) & 0xFFFF);
            v.push(clamp(Math.round((0.5 - lat / Math.PI) * 65535), 0, 65535));
            nz.push(Math.round(Zp * 255));
            cov.push(Math.round(clamp(R + 0.5 - d, 0, 1) * 255));
        }
        if (n > 0) { rowY.push(y); rowX.push(x0); rowN.push(n); }
    }
    return {
        y0: rowY[0], rows: rowY.length,
        rowX: Uint8Array.from(rowX), rowN: Uint8Array.from(rowN),
        dlon: Uint16Array.from(dlon), v: Uint16Array.from(v),
        nz: Uint8Array.from(nz), cov: Uint8Array.from(cov),
    };
}

function emitLUT(prefix, R, lut) {
    let s = '';
    s += cArray('uint8_t', `${prefix}_ROWX`, lut.rowX);
    s += cArray('uint8_t', `${prefix}_ROWN`, lut.rowN);
    s += cArray('uint16_t', `${prefix}_DLON`, lut.dlon);
    s += cArray('uint16_t', `${prefix}_V`, lut.v);
    s += cArray('uint8_t', `${prefix}_NZ`, lut.nz);
    s += cArray('uint8_t', `${prefix}_COV`, lut.cov);
    return s;
}

const earthLUT = sphereLUT(EARTH_R, EARTH_TILT_DEG);
const moonLUT = sphereLUT(MOON_R, 0);

// Atmosphere halo just outside the Earth's limb: x, y, strength, nx, ny
const halo = [];
for (let y = 0; y < SCREEN; y++) {
    for (let x = 0; x < SCREEN; x++) {
        const dx = x - CENTER, dy = y - CENTER;
        const d = Math.hypot(dx, dy);
        if (d <= EARTH_R - 0.5 || d > EARTH_R + HALO_PX) continue;
        let s = Math.exp(-Math.max(0, d - EARTH_R) / 3.0);
        if (d < EARTH_R + 0.5) s *= clamp(d - (EARTH_R - 0.5), 0, 1);
        const S = Math.round(s * 255);
        if (S < 6) continue;
        halo.push(x, y, S, Math.round(dx / d * 127) & 0xFF, Math.round(dy / d * 127) & 0xFF);
    }
}

// ---------- write files ----------
const banner = '// Generated by tools/gen_assets.js. Do not edit by hand.\n#include <stdint.h>\n\n';

fs.writeFileSync(path.join(outDir, 'tex_earth.c'), banner +
    cArray('uint16_t', 'TEX_EARTH_DAY', day565) +
    cArray('uint8_t', 'TEX_EARTH_AUX', aux) +
    cArray('uint8_t', 'TEX_CLOUDS', clouds));

fs.writeFileSync(path.join(outDir, 'tex_moon.c'), banner +
    cArray('uint8_t', 'TEX_MOON', moon));

fs.writeFileSync(path.join(outDir, 'lut_spheres.c'), banner +
    emitLUT('EARTH', EARTH_R, earthLUT) +
    emitLUT('MOON', MOON_R, moonLUT) +
    cArray('uint8_t', 'EARTH_HALO', Uint8Array.from(halo), 25));

const lutDecl = (p, l) => `
#define ${p}_Y0 ${l.y0}
#define ${p}_ROWS ${l.rows}
#define ${p}_PIXELS ${l.dlon.length}
extern const uint8_t  ${p}_ROWX[${l.rows}];      // first x of each row
extern const uint8_t  ${p}_ROWN[${l.rows}];      // pixels in each row
extern const uint16_t ${p}_DLON[${l.dlon.length}];   // longitude offset, 65536 = 360 deg
extern const uint16_t ${p}_V[${l.v.length}];      // 0 = north pole .. 65535 = south pole
extern const uint8_t  ${p}_NZ[${l.nz.length}];     // normal z * 255
extern const uint8_t  ${p}_COV[${l.cov.length}];    // edge coverage 0..255
`;

fs.writeFileSync(path.join(outDir, 'assets.h'),
`// Generated by tools/gen_assets.js. Do not edit by hand.
#ifndef ASSETS_H
#define ASSETS_H
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TEX_W ${TEX_W}
#define TEX_H ${TEX_H}
#define CLOUD_W ${CLOUD_W}
#define CLOUD_H ${CLOUD_H}

extern const uint16_t TEX_EARTH_DAY[TEX_W * TEX_H];   // RGB565
extern const uint8_t  TEX_EARTH_AUX[TEX_W * TEX_H];   // bit 7 water, bits 0-6 city lights
extern const uint8_t  TEX_CLOUDS[CLOUD_W * CLOUD_H];
extern const uint8_t  TEX_MOON[TEX_W * TEX_H];

#define EARTH_R ${EARTH_R}
#define EARTH_TILT_DEG ${EARTH_TILT_DEG}
#define MOON_R ${MOON_R}
${lutDecl('EARTH', earthLUT)}${lutDecl('MOON', moonLUT)}
#define EARTH_HALO_COUNT ${halo.length / 5}
extern const uint8_t EARTH_HALO[${halo.length}];     // x, y, strength, nx, ny (int8)

#ifdef __cplusplus
}
#endif
#endif
`);

console.log(`earth: ${earthLUT.dlon.length} px, moon: ${moonLUT.dlon.length} px, halo: ${halo.length / 5} px`);
