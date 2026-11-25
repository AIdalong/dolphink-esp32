#!/usr/bin/env node
/**
 * 生成 ePaper 3.97 首页四宫格中心 emoji 资产。
 *
 * 从 main/assets/emojiReading.png（3x3 贴纸表）裁出上中格（读书海豚），
 * 等比缩放后合成到圆形白底上，输出 RGBA PNG：
 *   - 圆盘外 alpha=0，盘缘 1px 线性抗锯齿；
 *   - 盘内为白底 + 灰度贴纸（ePaper flush 按 RGB565 < 0x7FFF → 黑）；
 *   - 贴纸内容按 ink 最大半径适配 R_FIT，保证与外圈弧线留白隙。
 *
 * 用法：node scripts/build_home_emoji.js [src.png] [out.png] [cols] [rows] [col] [row]
 *   默认 src=main/assets/emojiReading.png，out=main/assets/emoji_reading.png
 *   cols/rows：源图贴纸网格规格，默认 3x3；col/row：裁剪格坐标（0 起），默认 (1,0) 上中格。
 *   单张贴纸直出：node scripts/build_home_emoji.js sticker.png out.png 1 1 0 0
 *
 * 换贴纸：替换 emojiReading.png 对应格后重跑本脚本、重新编译。
 */

'use strict';

const fs = require('fs');
const path = require('path');
const zlib = require('zlib');

const ROOT = path.resolve(__dirname, '..');
const src = process.argv[2] || path.join(ROOT, 'main', 'assets', 'emojiReading.png');
const out = process.argv[3] || path.join(ROOT, 'main', 'assets', 'emoji_reading.png');
// 源图网格规格与目标格（0 起下标）；默认 3x3 贴纸表的上中格 (1,0)
const argOr = (i, dflt) => (process.argv.length > i && !isNaN(parseInt(process.argv[i], 10))
                                ? parseInt(process.argv[i], 10)
                                : dflt);
const GRID_COLS = argOr(4, 3);
const GRID_ROWS = argOr(5, 3);
const CELL_COL = argOr(6, 1);
const CELL_ROW = argOr(7, 0);

const DST = 188;        // = 2 * (cut_r - 12)，cut_r 见 custom_lcd_display.cc
const EDGE_R = 93;      // 圆盘不透明半径（含 1px 抗锯齿过渡）
const R_FIT = 90;       // 贴纸 ink 内容允许的最大半径

// ---------- PNG 解码（支持 colorType 0/2/6，8-bit） ----------
function decodePng(buf) {
  if (buf.readUInt32BE(0) !== 0x89504e47) throw new Error('not a PNG file');
  let pos = 8;
  let w = 0, h = 0, bitDepth = 0, colorType = 0;
  const idat = [];
  while (pos < buf.length) {
    const len = buf.readUInt32BE(pos);
    const type = buf.toString('ascii', pos + 4, pos + 8);
    const data = buf.subarray(pos + 8, pos + 8 + len);
    if (type === 'IHDR') {
      w = data.readUInt32BE(0);
      h = data.readUInt32BE(4);
      bitDepth = data[8];
      colorType = data[9];
      if (bitDepth !== 8) throw new Error(`unsupported bit depth ${bitDepth}`);
      if (![0, 2, 6].includes(colorType)) throw new Error(`unsupported colorType ${colorType}`);
    } else if (type === 'IDAT') {
      idat.push(data);
    } else if (type === 'IEND') {
      break;
    }
    pos += 12 + len;
  }
  const channels = { 0: 1, 2: 3, 6: 4 }[colorType];
  const raw = zlib.inflateSync(Buffer.concat(idat));
  const bpp = channels;
  const stride = w * bpp;
  const img = Buffer.alloc(stride * h);
  let rp = 0;
  for (let y = 0; y < h; y++) {
    const filter = raw[rp++];
    const row = img.subarray(y * stride, (y + 1) * stride);
    for (let i = 0; i < stride; i++) {
      const x = raw[rp + i];
      const a = i >= bpp ? row[i - bpp] : 0;
      const b = y > 0 ? img[(y - 1) * stride + i] : 0;
      const c = i >= bpp && y > 0 ? img[(y - 1) * stride + i - bpp] : 0;
      let v;
      switch (filter) {
        case 0: v = x; break;
        case 1: v = x + a; break;
        case 2: v = x + b; break;
        case 3: v = x + ((a + b) >> 1); break;
        case 4: {
          const p = a + b - c, pa = Math.abs(p - a), pb = Math.abs(p - b), pc = Math.abs(p - c);
          v = x + (pa <= pb && pa <= pc ? a : pb <= pc ? b : c);
          break;
        }
        default: throw new Error(`bad filter ${filter}`);
      }
      row[i] = v & 0xff;
    }
    rp += stride;
  }
  return { w, h, channels, img };
}

function toGray(dec) {
  const { w, h, channels, img } = dec;
  const gray = new Float32Array(w * h);
  for (let i = 0; i < w * h; i++) {
    let r, g, b;
    if (channels === 1) {
      r = g = b = img[i];
    } else {
      const o = i * channels;
      r = img[o]; g = img[o + 1]; b = img[o + 2];
      if (channels === 4) {
        const a = img[o + 3] / 255;
        r = r * a + 255 * (1 - a);
        g = g * a + 255 * (1 - a);
        b = b * a + 255 * (1 - a);
      }
    }
    gray[i] = (r * 11 + g * 59 + b * 30) / 100;
  }
  return gray;
}

// ---------- PNG 编码：RGBA 8-bit（colorType 6），filter 0 ----------
const crcTable = (() => {
  const t = new Uint32Array(256);
  for (let n = 0; n < 256; n++) {
    let c = n;
    for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1;
    t[n] = c >>> 0;
  }
  return t;
})();
function crc32(buf) {
  let c = 0xffffffff;
  for (const b of buf) c = crcTable[(c ^ b) & 0xff] ^ (c >>> 8);
  return (c ^ 0xffffffff) >>> 0;
}
function chunk(type, data) {
  const len = Buffer.alloc(4);
  len.writeUInt32BE(data.length);
  const body = Buffer.concat([Buffer.from(type), data]);
  const crc = Buffer.alloc(4);
  crc.writeUInt32BE(crc32(body));
  return Buffer.concat([len, body, crc]);
}

// ---------- 主流程 ----------
const dec = decodePng(fs.readFileSync(src));
console.log(`src: ${path.basename(src)} ${dec.w}x${dec.h} channels=${dec.channels}`);
const gray = toGray(dec);

// 裁目标格（GRID_COLS x GRID_ROWS 网格的第 CELL_COL,CELL_ROW 格）
const cw = Math.floor(dec.w / GRID_COLS), ch = Math.floor(dec.h / GRID_ROWS);
const cx0 = CELL_COL * cw, cy0 = CELL_ROW * ch;
console.log(`cell: [${cx0},${cx0 + cw}) x [${cy0},${cy0 + ch}) ${cw}x${ch}`);

// 背景灰度（四角 20x20 中位数），ink 阈值取 bg-32（源图底色为米白非纯白）
function bgMedian(x0, y0) {
  const v = [];
  for (let y = y0; y < y0 + 20; y++) {
    for (let x = x0; x < x0 + 20; x++) v.push(gray[(cy0 + y) * dec.w + (cx0 + x)]);
  }
  v.sort((a, b) => a - b);
  return v[v.length >> 1];
}
const bg = (bgMedian(0, 0) + bgMedian(cw - 20, 0) + bgMedian(0, ch - 20) + bgMedian(cw - 20, ch - 20)) / 4;
const INK_TH = bg - 32;
console.log(`bg=${bg.toFixed(0)} ink threshold=${INK_TH.toFixed(0)}`);

// ink bbox
let bx0 = cw, bx1 = -1, by0 = ch, by1 = -1;
for (let y = 0; y < ch; y++) {
  for (let x = 0; x < cw; x++) {
    if (gray[(cy0 + y) * dec.w + (cx0 + x)] < INK_TH) {
      if (x < bx0) bx0 = x;
      if (x > bx1) bx1 = x;
      if (y < by0) by0 = y;
      if (y > by1) by1 = y;
    }
  }
}
if (bx1 < 0) throw new Error('no ink found in cell');
const ccx = (bx0 + bx1 + 1) / 2, ccy = (by0 + by1 + 1) / 2;

// ink 最大半径（以 bbox 中心为基准）
let rMax = 0;
for (let y = 0; y < ch; y++) {
  for (let x = 0; x < cw; x++) {
    if (gray[(cy0 + y) * dec.w + (cx0 + x)] < INK_TH) {
      const dx = x + 0.5 - ccx, dy = y + 0.5 - ccy;
      const r = Math.sqrt(dx * dx + dy * dy);
      if (r > rMax) rMax = r;
    }
  }
}
const k = R_FIT / rMax;
console.log(`ink bbox: [${bx0},${bx1}]x[${by0},${by1}] center=(${ccx.toFixed(1)},${ccy.toFixed(1)}) rMax=${rMax.toFixed(1)} scale=${k.toFixed(3)}`);

// box-filter 重采样到 DST x DST + 圆形 alpha
const rgba = Buffer.alloc(DST * DST * 4);
for (let y = 0; y < DST; y++) {
  const dy = y + 0.5 - DST / 2;
  for (let x = 0; x < DST; x++) {
    const dx = x + 0.5 - DST / 2;
    const r = Math.sqrt(dx * dx + dy * dy);
    const alpha = Math.max(0, Math.min(255, Math.round((EDGE_R + 0.5 - r) * 255)));
    const o = (y * DST + x) * 4;
    rgba[o + 3] = alpha;
    if (alpha === 0) { rgba[o] = rgba[o + 1] = rgba[o + 2] = 255; continue; }
    // 输出像素映射回源 cell 的 box 区域
    const sx = ccx + dx / k, sy = ccy + dy / k;
    const x0 = sx - 0.5 / k, x1 = sx + 0.5 / k;
    const y0 = sy - 0.5 / k, y1 = sy + 0.5 / k;
    let sum = 0, area = 0;
    for (let syi = Math.floor(y0); syi < Math.min(Math.ceil(y1), ch); syi++) {
      const wy = Math.min(syi + 1, y1) - Math.max(syi, y0);
      if (wy <= 0) continue;
      for (let sxi = Math.floor(x0); sxi < Math.min(Math.ceil(x1), cw); sxi++) {
        const wx = Math.min(sxi + 1, x1) - Math.max(sxi, x0);
        if (wx <= 0) continue;
        sum += gray[(cy0 + syi) * dec.w + (cx0 + sxi)] * wx * wy;
        area += wx * wy;
      }
    }
    const g = area > 0 ? sum / area : 255;
    rgba[o] = rgba[o + 1] = rgba[o + 2] = Math.round(g);
  }
}

const ihdr = Buffer.alloc(13);
ihdr.writeUInt32BE(DST, 0);
ihdr.writeUInt32BE(DST, 4);
ihdr[8] = 8;   // bit depth
ihdr[9] = 6;   // colorType 6 = RGBA
const stride = DST * 4;
const rows = Buffer.alloc((stride + 1) * DST);
for (let y = 0; y < DST; y++) {
  rows[y * (stride + 1)] = 0; // filter: None
  rgba.copy(rows, y * (stride + 1) + 1, y * stride, (y + 1) * stride);
}
const png = Buffer.concat([
  Buffer.from([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]),
  chunk('IHDR', ihdr),
  chunk('IDAT', zlib.deflateSync(rows, { level: 9 })),
  chunk('IEND', Buffer.alloc(0)),
]);
fs.writeFileSync(out, png);
console.log(`OK -> ${out} (${DST}x${DST} rgba8, ${png.length} bytes)`);
