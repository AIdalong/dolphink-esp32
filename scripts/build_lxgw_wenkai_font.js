#!/usr/bin/env node
/**
 * 生成霞鹜文楷(LXGW WenKai) cbin 字体资产，替代默认 noto sans 全局 UI 字体。
 *
 * 用法（在仓库根目录）：
 *   node scripts/build_lxgw_wenkai_font.js --ttf <LXGWWenKai-Regular.ttf> [--weight medium] \
 *       [--size 30] [--bpp 4] [--out <output.bin>]
 *
 * 流程（与 managed_components/78__xiaozhi-fonts 的 build.py 完全同构）：
 *   1. 读 78__xiaozhi-fonts/charsets/common.json 字符集（约 6800 码点）
 *   2. fontkit 读 TTF cmap 求交集（文楷覆盖约 6600，缺失主要为韩文/泰文/阿拉伯文）
 *   3. 用 78/lv_font_conv@c420999（cbin fork）转换，--no-compress --no-prefilter --force-fast-kern-format
 *
 * 产物命名必须匹配 *_common_<size>_<bpp>.bin，build_default_assets.py 据此写 index.json 的
 * text_font_meta（charset/size/bpp）。CMakeLists 通过 --text_font_file 打包进资产分区。
 *
 * 依赖：node >= 18、git、网络（首次自动安装 fontkit 与 lv_font_conv，均在 build/ 下，不入库）。
 */

'use strict';

const { execFileSync } = require('child_process');
const fs = require('fs');
const path = require('path');

const ROOT = path.resolve(__dirname, '..');
const FONTS_DIR = path.join(ROOT, 'main', 'assets', 'fonts');
const WORK_DIR = path.join(ROOT, 'build', 'fonttool');
const CHARSET_JSON = path.join(ROOT, 'managed_components', '78__xiaozhi-fonts', 'charsets', 'common.json');
const CONVERTER_REPO = 'https://github.com/78/lv_font_conv.git';
const CONVERTER_COMMIT = 'c420999fe79adb0bc2a480c4a64fd33fc6e34519';

function sh(cmd, args, opts = {}) {
  execFileSync(cmd, args, { stdio: 'inherit', ...opts });
}

function npm(args, cwd) {
  // Node 20.12+ 在 Windows 上禁止 spawnSync 直接执行 .cmd（EINVAL），必须经 shell
  const npmCmd = process.platform === 'win32' ? 'npm.cmd' : 'npm';
  const line = [npmCmd, ...args].map((a) => (/\s/.test(a) ? `"${a}"` : a)).join(' ');
  execFileSync(line, { stdio: 'inherit', shell: process.platform === 'win32', cwd });
}

function ensureConverter() {
  const dir = path.join(WORK_DIR, 'lv_font_conv');
  const marker = path.join(dir, '.installed-commit');
  if (fs.existsSync(marker) && fs.readFileSync(marker, 'utf8').trim() === CONVERTER_COMMIT) return dir;
  fs.rmSync(dir, { recursive: true, force: true });
  fs.mkdirSync(dir, { recursive: true });
  // 直连失败时回退 gitclone.com 镜像
  const remotes = [CONVERTER_REPO, 'https://gitclone.com/github.com/78/lv_font_conv.git'];
  let ok = false;
  for (const remote of remotes) {
    try {
      sh('git', ['-c', 'http.version=HTTP/1.1', 'clone', '--quiet', '--depth', '1', remote, dir]);
      ok = fs.existsSync(path.join(dir, 'package.json'));
      if (ok) break;
    } catch (e) {
      console.warn(`clone failed from ${remote}: ${e.message}`);
    }
  }
  if (!ok) throw new Error('unable to clone lv_font_conv (github direct and mirror both failed)');
  try {
    sh('git', ['-C', dir, 'fetch', '--quiet', CONVERTER_REPO.replace('https://github.com', 'https://gitclone.com/github.com'), CONVERTER_COMMIT]);
  } catch (e) {
    try { sh('git', ['-C', dir, 'fetch', '--quiet', CONVERTER_REPO, CONVERTER_COMMIT]); } catch (e2) { /* 浅克隆可能已含该 commit */ }
  }
  try { sh('git', ['-C', dir, 'checkout', '--quiet', CONVERTER_COMMIT]); } catch (e) {
    console.warn('warning: pinned commit unavailable, using HEAD (cbin format may differ)');
  }
  npm(['ci', '--omit=dev', '--ignore-scripts'], dir);
  fs.writeFileSync(marker, CONVERTER_COMMIT + '\n');
  return dir;
}

function ensureFontkit() {
  try {
    require.resolve('fontkit', { paths: [path.join(WORK_DIR, 'fontkit', 'node_modules')] });
  } catch (e) {
    fs.mkdirSync(path.join(WORK_DIR, 'fontkit'), { recursive: true });
    npm(['install', 'fontkit', '--no-audit', '--no-fund'], path.join(WORK_DIR, 'fontkit'));
  }
  return require(path.join(WORK_DIR, 'fontkit', 'node_modules', 'fontkit'));
}

function compactRanges(sorted) {
  const parts = [];
  let start = sorted[0], prev = sorted[0];
  for (let i = 1; i < sorted.length; i++) {
    if (sorted[i] === prev + 1) { prev = sorted[i]; continue; }
    parts.push(start === prev ? `0x${start.toString(16)}` : `0x${start.toString(16)}-0x${prev.toString(16)}`);
    start = prev = sorted[i];
  }
  parts.push(start === prev ? `0x${start.toString(16)}` : `0x${start.toString(16)}-0x${prev.toString(16)}`);
  return parts.join(',');
}

function main() {
  const args = {};
  const argv = process.argv.slice(2);
  for (let i = 0; i < argv.length; i += 2) args[argv[i].replace(/^--/, '')] = argv[i + 1];

  const ttf = args.ttf;
  const weight = args.weight || 'medium';
  const size = parseInt(args.size || '30', 10);
  const bpp = parseInt(args.bpp || '4', 10);
  const out = args.out || path.join(FONTS_DIR, `font_lxgw_wk_common_${size}_${bpp}.bin`);
  // 资产文件名（含 .bin）必须 ≤31 字符：mmap_assets_table.asset_name[32] 需要 \0 终止，
  // 且必须保留 _common_<size>_<bpp> 尾缀（build_default_assets.py 靠它写 text_font_meta）。
  if (path.basename(out).length >= 32) {
    console.error('Error: asset file name must be <= 31 chars (NUL terminator required by mmap_assets_table)');
    process.exit(1);
  }
  if (!ttf || !fs.existsSync(ttf)) {
    console.error('usage: node scripts/build_lxgw_wenkai_font.js --ttf <LXGWWenKai-<Weight>.ttf> [--weight name] [--size 30] [--bpp 4] [--out path]');
    process.exit(1);
  }

  const charset = JSON.parse(fs.readFileSync(CHARSET_JSON, 'utf8'));
  const requested = new Set(charset.codepoints);

  const fontkit = ensureFontkit();
  const font = fontkit.openSync(ttf);
  const cmap = new Set(font.characterSet);
  const covered = [...requested].filter((cp) => cmap.has(cp)).sort((a, b) => a - b);
  const missingCjk = [...requested].filter((cp) => !cmap.has(cp) && cp >= 0x4e00 && cp <= 0x9fff);
  console.log(`charset coverage: ${covered.length}/${requested.size} (missing CJK basic: ${missingCjk.length})`);
  if (covered.length === 0) throw new Error('TTF covers none of the common charset');

  fs.mkdirSync(WORK_DIR, { recursive: true });
  fs.mkdirSync(path.dirname(out), { recursive: true });
  const rangesFile = path.join(WORK_DIR, `ranges_${path.basename(ttf, '.ttf')}.txt`);
  fs.writeFileSync(rangesFile, compactRanges(covered));

  const converter = ensureConverter();
  // ranges 文本约 40KB，超过 Windows 32K 命令行限制（spawn 也受限），固定经临时包装脚本传入
  const wrapper = path.join(WORK_DIR, 'convert_wrapper.js');
  const cfgPath = path.join(WORK_DIR, 'convert_cfg.json');
  fs.writeFileSync(cfgPath, JSON.stringify({ font: ttf, bpp, size, rangesFile, output: out }));
  fs.writeFileSync(wrapper, [
    "const fs = require('fs');",
    `const cli = require(${JSON.stringify(path.join(converter, 'lib', 'cli'))});`,
    "const cfg = JSON.parse(fs.readFileSync(process.argv[2], 'utf8').replace(/^\\uFEFF/, ''));",
    "const ranges = fs.readFileSync(cfg.rangesFile, 'utf8').trim();",
    "cli.run(['--no-compress','--no-prefilter','--force-fast-kern-format','--font',cfg.font,'--format','cbin','--bpp',String(cfg.bpp),'--size',String(cfg.size),'-r',ranges,'-o',cfg.output])",
    "  .catch(err => { console.error(err.stack || err.message); process.exit(1); });",
  ].join('\n'));
  execFileSync(process.execPath, [wrapper, cfgPath], { stdio: 'inherit' });

  const outStat = fs.statSync(out);
  console.log(`OK -> ${out} (${(outStat.size / 1048576).toFixed(2)} MB)`);
  console.log('next: CMakeLists 对应板级分支的 TEXT_FONT_FILE 指向该文件后重新编译烧录。');
}

main();
