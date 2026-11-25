#!/usr/bin/env node
/**
 * 生成开机图资产：JPEG → 灰度 → Atkinson 抖动 → 8-bit 灰度 PNG。
 *
 * 用法：node scripts/build_boot_bg.js [src.jpg] [out.png]
 *   默认 src=main/assets/bg0.jpg，out=main/assets/boot_bg.png
 *
 * 为什么是灰度 PNG 而不是 LVGL I1：I1 属于 indexed 格式，软件渲染下
 * lv_bin_decoder 的 decode_indexed 需要临时 1.15MB 转换缓冲且 palette 约定
 * 特殊；灰度 PNG 走 lodepng → ARGB8888 → blend 路径，与原 logo.png 完全
 * 同构（已验证可用）。
 *
 * 换开机图：替换 bg0.jpg 后重跑本脚本、重新编译（要求原图尺寸=480x800）。
 */

'use strict';

const fs = require('fs');
const path = require('path');
const zlib = require('zlib');

const ROOT = path.resolve(__dirname, '..');
const jpeg = require(path.join(ROOT, 'build', 'fonttool', 'node_modules', 'jpeg-js'));

const src = process.argv[2] || path.join(ROOT, 'main', 'assets', 'bg0.jpg');
const out = process.argv[3] || path.join(ROOT, 'main', 'assets', 'boot_bg.png');

const raw = jpeg.decode(fs.readFileSync(src), { useTArray: true, formatAsRGBA: false });
const { width: w, height: h, data } = raw;

// 灰度（ITU-R BT.601，与固件封面管线同款权重）
const gray = new Float32Array(w * h);
for (let i = 0; i < w * h; i++) {
  gray[i] = (data[i * 3] * 11 + data[i * 3 + 1] * 59 + data[i * 3 + 2] * 30) / 100;
}

// Atkinson 抖动：误差 1/8 扩散到右、下、右下、左下二、右下二，其余丢弃（图案干净）
for (let y = 0; y < h; y++) {
  for (let x = 0; x < w; x++) {
    const i = y * w + x;
    const oldv = gray[i];
    const newv = oldv < 128 ? 0 : 255;
    const err = (oldv - newv) / 8;
    for (const [nx, ny] of [[x + 1, y], [x + 2, y], [x - 1, y + 1], [x, y + 1], [x + 1, y + 1]]) {
      if (nx < 0 || nx >= w || ny >= h) continue;
      gray[ny * w + nx] += err;
    }
    gray[i] = newv;
  }
}

// PNG：灰度 8-bit（colorType 0），filter 0（None）逐行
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

const ihdr = Buffer.alloc(13);
ihdr.writeUInt32BE(w, 0);
ihdr.writeUInt32BE(h, 4);
ihdr[8] = 8;   // bit depth
ihdr[9] = 0;   // colorType 0 = grayscale
const rows = Buffer.alloc((w + 1) * h);
for (let y = 0; y < h; y++) {
  rows[y * (w + 1)] = 0; // filter: None
  for (let x = 0; x < w; x++) {
    rows[y * (w + 1) + 1 + x] = gray[y * w + x] >= 128 ? 255 : 0;
  }
}
const png = Buffer.concat([
  Buffer.from([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]),
  chunk('IHDR', ihdr),
  chunk('IDAT', zlib.deflateSync(rows, { level: 9 })),
  chunk('IEND', Buffer.alloc(0)),
]);
fs.writeFileSync(out, png);
console.log(`OK -> ${out} (${w}x${h} gray8, ${png.length} bytes)`);
