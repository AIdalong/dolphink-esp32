#!/usr/bin/env node
/**
 * 生成 ePaper 3.97 开机图资产：PNG → 等比缩放到 480x800 → 灰度 PNG。
 *
 * 用法：node scripts/build_boot_logo.js [src.png] [out.png]
 *   默认 src=main/assets/logo.png，out=main/assets/boot_logo.png
 *
 * 与 build_boot_bg.js 的区别：输入是 PNG（支持任意尺寸，自动 area-average
 * 缩放），不做 Atkinson 抖动 —— 开机图是白底线稿（logo），抖动会把灰色
 * 块变成噪点；直接阈值即可（固件 flush 以 RGB565 < 0x7FFF → 黑）。
 *
 * 灰度 8-bit PNG 走 lodepng → ARGB8888 → blend 路径，与 zhongchou.png
 * 完全同构（已验证可用）。
 *
 * 换开机图：替换 logo.png 后重跑本脚本、重新编译。
 */

'use strict';

const fs = require('fs');
const path = require('path');
const zlib = require('zlib');

const ROOT = path.resolve(__dirname, '..');
const src = process.argv[2] || path.join(ROOT, 'main', 'assets', 'logo.png');
const out = process.argv[3] || path.join(ROOT, 'main', 'assets', 'boot_logo.png');

const DST_W = 480;
const DST_H = 800;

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
  // unfilter（bpp 按字节）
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

// ---------- 灰度化（RGBA 先合成到白底） ----------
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

// ---------- area-average 缩放到 DST_W x DST_H ----------
function resize(gray, sw, sh) {
  const dst = new Float32Array(DST_W * DST_H);
  for (let dy = 0; dy < DST_H; dy++) {
    const y0 = (dy * sh) / DST_H, y1 = ((dy + 1) * sh) / DST_H;
    for (let dx = 0; dx < DST_W; dx++) {
      const x0 = (dx * sw) / DST_W, x1 = ((dx + 1) * sw) / DST_W;
      let sum = 0, area = 0;
      for (let sy = Math.floor(y0); sy < Math.min(Math.ceil(y1), sh); sy++) {
        const cy = Math.min(sy + 1, y1) - Math.max(sy, y0);
        if (cy <= 0) continue;
        for (let sx = Math.floor(x0); sx < Math.min(Math.ceil(x1), sw); sx++) {
          const cx = Math.min(sx + 1, x1) - Math.max(sx, x0);
          if (cx <= 0) continue;
          sum += gray[sy * sw + sx] * cx * cy;
          area += cx * cy;
        }
      }
      dst[dy * DST_W + dx] = sum / area;
    }
  }
  return dst;
}

// ---------- PNG 编码：灰度 8-bit（colorType 0），filter 0 ----------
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

const dec = decodePng(fs.readFileSync(src));
console.log(`src: ${path.basename(src)} ${dec.w}x${dec.h} channels=${dec.channels}`);
const gray = toGray(dec);
const small = resize(gray, dec.w, dec.h);

const ihdr = Buffer.alloc(13);
ihdr.writeUInt32BE(DST_W, 0);
ihdr.writeUInt32BE(DST_H, 4);
ihdr[8] = 8;   // bit depth
ihdr[9] = 0;   // colorType 0 = grayscale
const rows = Buffer.alloc((DST_W + 1) * DST_H);
for (let y = 0; y < DST_H; y++) {
  rows[y * (DST_W + 1)] = 0; // filter: None
  for (let x = 0; x < DST_W; x++) {
    rows[y * (DST_W + 1) + 1 + x] = Math.round(small[y * DST_W + x]);
  }
}
const png = Buffer.concat([
  Buffer.from([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]),
  chunk('IHDR', ihdr),
  chunk('IDAT', zlib.deflateSync(rows, { level: 9 })),
  chunk('IEND', Buffer.alloc(0)),
]);
fs.writeFileSync(out, png);
console.log(`OK -> ${out} (${DST_W}x${DST_H} gray8, ${png.length} bytes)`);
