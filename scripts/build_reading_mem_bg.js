#!/usr/bin/env node
/**
 * 生成屏保模式四"阅读记录"底图资产：readingmem.PNG → 480x800 灰度 PNG，
 * 并把需要动态渲染的数字/文字区域挖空（填充局部底色），固件运行时在挖空处
 * 按 SsReadingSlot 槽位绘制实时数据。
 *
 * 用法：node scripts/build_reading_mem_bg.js [src.png] [out.png]
 *   默认 src=main/assets/readingmem.PNG，out=main/assets/reading_mem_bg.png
 *
 * 与 build_boot_logo.js 的区别：
 *  - 输入是彩色插画（971x1620），灰度化后不做阈值/抖动，保留 8 位灰阶 ——
 *    固件 4 灰 flush（BuildScreensaverGrayPlanes）按 luma>>6 量化双平面；
 *  - 挖空区域（BLANK_REGIONS，DST 坐标系）覆盖底图上印死的数字，填充色取
 *    区域右缘外侧采样的局部底色（米色背景/白色卡片），避免运行时叠加出现
 *    "双层数字"。
 *
 * 换底图：替换 readingmem.PNG 后按需微调 BLANK_REGIONS，重跑本脚本、重新编译。
 */

'use strict';

const fs = require('fs');
const path = require('path');
const zlib = require('zlib');

const ROOT = path.resolve(__dirname, '..');
// 调试：node scripts/build_reading_mem_bg.js --crops <dir> 输出各挖空区域放大 3x 裁剪图
const cropArgIdx = process.argv.indexOf('--crops');
const cropDir = cropArgIdx > 0 ? process.argv[cropArgIdx + 1] : null;
const cropValueAt = cropDir ? process.argv.indexOf(cropDir, cropArgIdx) : -1;
const positionals = process.argv.slice(2).filter((a, i) => !a.startsWith('-') && i + 2 !== cropValueAt);
const src = positionals[0] || path.join(ROOT, 'main', 'assets', 'readingmem.PNG');
const out = positionals[1] || path.join(ROOT, 'main', 'assets', 'reading_mem_bg.png');

const DST_W = 480;
const DST_H = 800;

// 挖空区域（DST 480x800 坐标系，x0,y0,x1,y1 右/下开区间），覆盖底图印死的
// 动态数字及其紧邻单位词（单位词随数字位数变化位置，必须一并挖空由固件重绘）。
// 静态装饰文字（"累计阅读时长"标签、"好棒！又是充实的一天！"等）保留不挖。
// fill: 'right' = 取区域右侧紧邻像素均色（卡片/背景底色），或直接指定灰度 0~255。
const BLANK_REGIONS = [
  // 边界经 3x 放大裁剪图逐区校准：只挖动态数字/单位及其紧邻装饰（笔刷线），
  // 不触碰静态标签、太阳/柱状图/帆船等装饰图形
  { id: 'hero_today',   x0: 48,  y0: 130, x1: 224, y1: 212, fill: 'left' },  // "48 分钟"大字+底部笔刷线（右侧是海豚插画，取左侧底色）
  { id: 'card_total',   x0: 92,  y0: 388, x1: 236, y1: 458, fill: 'right' }, // "1868 分钟"+"≈ 31 小时"+装饰线
  { id: 'card_days',    x0: 302, y0: 392, x1: 410, y1: 428, fill: 'right' }, // "42 天"（下方"每天都在变好"保留）
  { id: 'card_books',   x0: 92,  y0: 500, x1: 222, y1: 545, fill: 'right' }, // "18 本"+星光装饰
  { id: 'card_month',   x0: 300, y0: 496, x1: 405, y1: 542, fill: 'right' }, // "628 分钟"（右侧柱状图保留）
  { id: 'month_delta',  x0: 296, y0: 542, x1: 405, y1: 560, fill: 'right' }, // "比上月多 32% ↗"
  { id: 'today_rank',   x0: 80,  y0: 630, x1: 172, y1: 682, fill: 'right' }, // "第 2 名"+底部笔刷线
  { id: 'today_top',    x0: 70,  y0: 708, x1: 236, y1: 761, fill: 'right' }, // "今日阅读·《宇宙简史》 2小时"（2026-11-09 起固件不再渲染该区域，持续留白）
  { id: 'clock',        x0: 336, y0: 20,  x1: 398, y1: 44,  fill: 'left' },  // 顶部 "20:30"（运行时画当前时间）
  { id: 'status_icons', x0: 400, y0: 16,  x1: 464, y1: 46,  fill: 'left' },  // 顶部右侧 WiFi/电池图标（按需求去除）
];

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

// ---------- 挖空：区域填局部底色 ----------
function sampleFill(gray, r) {
  // 取区域一侧紧邻 3 列/列带像素的中位均值作底色（避开区域内残留笔画）
  const band = 4;
  let sum = 0, n = 0;
  const xs = r.fill === 'left'
    ? [...Array(band).keys()].map((k) => r.x0 - 1 - k)
    : [...Array(band).keys()].map((k) => r.x1 + k);
  for (const x of xs) {
    if (x < 0 || x >= DST_W) continue;
    for (let y = r.y0; y < r.y1; y++) {
      sum += gray[y * DST_W + x];
      n++;
    }
  }
  return n > 0 ? Math.round(sum / n) : 255;
}

function blankRegions(gray) {
  for (const r of BLANK_REGIONS) {
    const fill = typeof r.fill === 'number' ? r.fill : sampleFill(gray, r);
    for (let y = Math.max(0, r.y0); y < Math.min(DST_H, r.y1); y++) {
      for (let x = Math.max(0, r.x0); x < Math.min(DST_W, r.x1); x++) {
        gray[y * DST_W + x] = fill;
      }
    }
    console.log(`blank ${r.id}: fill=${fill} rect=(${r.x0},${r.y0})-(${r.x1},${r.y1})`);
  }
}

// ---------- PNG 编码：灰度 8-bit（colorType 0），filter 0 ----------
function encodePng(gray, w, h) {
  const ihdr = Buffer.alloc(13);
  ihdr.writeUInt32BE(w, 0);
  ihdr.writeUInt32BE(h, 4);
  ihdr[8] = 8;   // bit depth
  ihdr[9] = 0;   // colorType 0 = grayscale
  const rows = Buffer.alloc((w + 1) * h);
  for (let y = 0; y < h; y++) {
    rows[y * (w + 1)] = 0; // filter: None
    for (let x = 0; x < w; x++) {
      rows[y * (w + 1) + 1 + x] = Math.round(gray[y * w + x]);
    }
  }
  return Buffer.concat([
    Buffer.from([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]),
    chunk('IHDR', ihdr),
    chunk('IDAT', zlib.deflateSync(rows, { level: 9 })),
    chunk('IEND', Buffer.alloc(0)),
  ]);
}

// 调试裁剪：区域外扩 margin，3x 最近邻放大，输出 before/after
function emitCrops(before, after) {
  fs.mkdirSync(cropDir, { recursive: true });
  const M = 30, S = 3;
  for (const r of BLANK_REGIONS) {
    const x0 = Math.max(0, r.x0 - M), y0 = Math.max(0, r.y0 - M);
    const x1 = Math.min(DST_W, r.x1 + M), y1 = Math.min(DST_H, r.y1 + M);
    const w = x1 - x0, h = y1 - y0;
    for (const [tag, img] of [['before', before], ['after', after]]) {
      const crop = new Float32Array(w * S * h * S);
      for (let y = 0; y < h * S; y++) {
        for (let x = 0; x < w * S; x++) {
          crop[y * w * S + x] = img[(y0 + Math.floor(y / S)) * DST_W + (x0 + Math.floor(x / S))];
        }
      }
      fs.writeFileSync(path.join(cropDir, `${r.id}_${tag}.png`), encodePng(crop, w * S, h * S));
    }
  }
  console.log(`crops -> ${cropDir}`);
}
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
  for (let i = 0; i < buf.length; i++) {
    c = crcTable[(c ^ buf[i]) & 0xff] ^ (c >>> 8);
  }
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
const beforeBlank = Float32Array.from(small);
blankRegions(small);
if (cropDir) emitCrops(beforeBlank, small);

fs.writeFileSync(out, encodePng(small, DST_W, DST_H));
console.log(`OK -> ${out} (${DST_W}x${DST_H} gray8, ${fs.statSync(out).size} bytes)`);
