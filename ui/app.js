'use strict';

const $ = (s) => document.querySelector(s);
const el = (id) => document.getElementById(id);

let targets = [];
let allowFull = false;
let xhr = null;
let poll = null;
let imgInfo = null;

const fmt = (n) => {
  const u = ['B', 'KiB', 'MiB', 'GiB'];
  let i = 0;
  while (n >= 1024 && i < u.length - 1) { n /= 1024; i++; }
  return n.toFixed(i ? 1 : 0) + ' ' + u[i];
};
const hex = (n) => '0x' + n.toString(16).toUpperCase();

function log(msg) {
  const box = el('log');
  box.textContent += msg + '\n';
  box.scrollTop = box.scrollHeight;
}

function setBar(id, pct, done) {
  const bar = el(id);
  bar.firstElementChild.style.width = Math.max(0, Math.min(100, pct)) + '%';
  bar.classList.toggle('done', !!done);
}

async function api(path, opts) {
  const r = await fetch(path, opts);
  const text = await r.text();
  try { return JSON.parse(text); } catch (e) { return { error: r.status, message: text }; }
}

/* ---------- 镜像 GPT 解析 ---------- */

const u64 = (dv, off) => Number(dv.getBigUint64(off, true));

const TYPE_NAMES = {
  'ebd0a0a2-b9e5-4433-87c0-68b6b72699c7': 'data',
  '0fc63daf-8483-4772-8e79-3d69d8477de4': 'linux',
  '0657fd6d-a4ab-43c4-84e5-0933c84b4f4f': 'swap',
  'c12a7328-f81f-11d2-ba4b-00a0c93ec93b': 'efi',
  '21686148-6449-6e6f-744e-656564454649': 'bios',
};

function guidStr(b, off) {
  const h = (i) => b[off + i].toString(16).padStart(2, '0');
  return `${h(3)}${h(2)}${h(1)}${h(0)}-${h(5)}${h(4)}-${h(7)}${h(6)}-${h(8)}${h(9)}-${h(10)}${h(11)}${h(12)}${h(13)}${h(14)}${h(15)}`;
}

function utf16Name(b, off) {
  let s = '';
  for (let i = 0; i < 36; i++) {
    const c = b[off + i * 2] | (b[off + i * 2 + 1] << 8);
    if (!c) break;
    s += String.fromCharCode(c);
  }
  return s;
}

const RKFW_PROTECT = ['bootloader', 'uboot', 'trust', 'security'];

function ascii(b, off, n) {
  let s = '';
  for (let i = 0; i < n && off + i < b.length; i++) {
    const c = b[off + i];
    if (!c) break;
    s += String.fromCharCode(c);
  }
  return s;
}

/* 逐字节转字符，遇到 \0 也不停（parameter.txt 带二进制前缀） */
function latin1(b, off, n) {
  let s = '';
  const end = Math.min(b.length, off + n);
  for (let i = off; i < end; i += 4096) {
    s += String.fromCharCode.apply(null, b.subarray(i, Math.min(i + 4096, end)));
  }
  return s;
}

function parseMtdparts(text) {
  const m = text.match(/mtdparts=[^:]*:([^\r\n]*)/);
  if (!m) return null;
  const map = {};
  for (const seg of m[1].split(',')) {
    const mm = seg.trim().match(/^(-?0x[0-9a-fA-F]+)@(0x[0-9a-fA-F]+)\(([^):]+)/);
    if (!mm) continue;
    map[mm[3]] = {
      off: parseInt(mm[2], 16) * 512,
      size: mm[1] === '-' ? 0 : parseInt(mm[1], 16) * 512,
    };
  }
  return map;
}

/* RK 打包固件：RKFW 头 + RKAF 目录 + package-file 清单 + parameter.txt 分区表 */
async function analyzeRkfw(file, head) {
  let rkaf = -1;
  for (let i = 0x800; i + 4 <= head.length; i++) {
    if (head[i] === 0x52 && head[i + 1] === 0x4B &&
        head[i + 2] === 0x41 && head[i + 3] === 0x46) { rkaf = i; break; }
  }
  if (rkaf < 0) return null;

  const dv = new DataView(head.buffer);
  const names = [];
  const pos = [];
  const size = [];

  for (let i = 0; i < 64; i++) {
    const b = rkaf + 0xEC + i * 0x70;
    if (b + 0x70 > head.length) break;
    const nm = ascii(head, b + 0x10, 32).trim();
    if (!nm) break;
    names.push(nm);
    pos.push(dv.getUint32(b, true));
    size.push(dv.getUint32(b + 0x0C, true));
  }
  if (!names.length) return null;

  /*
   * RKAF 目录里 pos[]/size[] 与名字错开一位：
   *   pos[0]=0x800 是 package-file 清单，pos[1]=0x1000 才是 bootloader 数据，
   *   size[i] 则正好是 pos[i] 那一段的长度。
   * 所以第 i 段名字 = i==0 ? 'package-file' : names[i-1]，
   * 最后一段（super）紧接在上一段末尾，长度到文件结尾。
   */
  const starts = pos.slice();
  starts.push(pos[pos.length - 1] + size[size.length - 1]);

  const pnames = ['package-file'].concat(names);
  const psizes = size.slice();
  psizes.push(file.size - starts[starts.length - 1]);

  let pmap = {};
  let parmText = '';
  const pIdx = pnames.indexOf('parameter');
  if (pIdx > 0) {
    const s = rkaf + starts[pIdx];
    const raw = new Uint8Array(await file.slice(s, s + 8192).arrayBuffer());
    parmText = latin1(raw, 0, raw.length);
    pmap = parseMtdparts(parmText) || {};
  }

  const parts = [];
  for (let i = 0; i < pnames.length; i++) {
    const nm = pnames[i];
    const pm = pmap[nm];
    let sz = psizes[i];
    if (pm && pm.size) sz = Math.min(sz, pm.size);
    if (sz <= 0) continue;

    /* bootloader 不占分区，RK 约定放 LBA64（32KiB） */
    const dev = pm ? pm.off : (nm === 'bootloader' ? 0x8000 : null);
    parts.push({
      idx: i + 1,
      name: nm,
      fileOff: rkaf + starts[i],
      size: sz,
      devOff: dev,
      write: dev !== null && nm !== 'package-file' && nm !== 'backup',
    });
  }

  let sparseSuper = null;
  const sup = parts.find((p) => p.name === 'super' && p.devOff !== null);
  if (sup) {
    const probe = new Uint8Array(await file.slice(sup.fileOff, sup.fileOff + 4).arrayBuffer());
    if (new DataView(probe.buffer).getUint32(0, true) === 0xed26ff3a)
      sparseSuper = { fileOff: sup.fileOff, devOff: sup.devOff, size: sup.size };
  }

  return { rkfw: true, size: file.size, rkaf, parts, model: 'RKAF', parmText, pmap, sparseSuper };
}

/*
 * 把 parameter.txt 的分区表压成 U-Boot 认的一段：
 * "name:start:size,name:start:size,..."，单位扇区、十六进制、不带 0x，
 * size 用 "-" 表示吃掉剩余空间。U-Boot 拿它重写 GPT，这样换包
 * （rk3588_u / rk3588_box 布局不同）也不会出现 GPT 与数据错位。
 */
function partsSpec(pmap) {
  const out = [];
  for (const [name, v] of Object.entries(pmap || {})) {
    const st = (v.off / 512).toString(16);
    const sz = v.size ? (v.size / 512).toString(16) : '-';
    out.push(`${name}:${st}:${sz}`);
  }
  return out.join(',');
}

/*
 * super.img 在 RK 包里是 Android sparse 格式，必须展开成 raw 才能写进分区。
 * 这里不分配内存：把 raw 分段、fill 块、dont-care 块拼成 Blob，交给 XHR 流式发送。
 */
const SPARSE_MAGIC = 0xed26ff3a;

/* 逐块走一遍 sparse 头：只读 12 字节块头，不碰数据 */
async function* sparseChunks(file, start) {
  const rd = async (off, len) =>
    new Uint8Array(await file.slice(off, off + len).arrayBuffer());

  const hdr = await rd(start, 28);
  const dv = new DataView(hdr.buffer);
  if (dv.getUint32(0, true) !== SPARSE_MAGIC) throw new Error('not a sparse image');

  const fileHdrSz = dv.getUint16(8, true);
  const chunkHdrSz = dv.getUint16(10, true);
  const blk = dv.getUint32(12, true);
  const raw = dv.getUint32(16, true) * blk;

  let off = start + fileHdrSz;
  let made = 0;

  while (off + chunkHdrSz <= file.size && made < raw) {
    const ch = await rd(off, chunkHdrSz);
    const cdv = new DataView(ch.buffer);
    const type = cdv.getUint16(0, true);
    const chunkSz = cdv.getUint32(4, true);
    const totalSz = cdv.getUint32(8, true);
    const bytes = chunkSz * blk;

    yield { type, dataOff: off + chunkHdrSz, bytes };

    made += bytes;
    if (!totalSz) break;
    off += totalSz;
  }

  yield { type: 'end', raw, made };
}

/* 展开成 raw：raw 段直接引用原文件，fill 段用 1MiB 模式块平铺，dont-care 补零 */
async function expandSparse(file, start) {
  const parts = [file.slice(0, start)];
  const fills = new Map();
  let raw = 0;
  let made = 0;

  for await (const c of sparseChunks(file, start)) {
    if (c.type === 'end') { raw = c.raw; made = c.made; break; }

    if (c.type === 0xcac1) {
      parts.push(file.slice(c.dataOff, c.dataOff + c.bytes));
    } else if (c.type === 0xcac2) {
      const p = new Uint8Array(await file.slice(c.dataOff, c.dataOff + 4).arrayBuffer());
      const key = (p[0] | (p[1] << 8) | (p[2] << 16) | (p[3] << 24)) >>> 0;
      let unit = fills.get(key);
      if (!unit) {
        const n = 1024 * 1024;
        const u = new Uint8Array(n);
        const udv = new DataView(u.buffer);
        for (let i = 0; i < n; i += 4) udv.setUint32(i, key, true);
        unit = new Blob([u]);
        fills.set(key, unit);
      }
      for (let left = c.bytes; left > 0;) {
        const n = Math.min(unit.size, left);
        parts.push(n === unit.size ? unit : unit.slice(0, n));
        left -= n;
      }
    } else if (c.type === 0xcac3) {
      const zero = new Blob([new Uint8Array(1024 * 1024)]);
      for (let left = c.bytes; left > 0;) {
        const n = Math.min(zero.size, left);
        parts.push(n === zero.size ? zero : zero.slice(0, n));
        left -= n;
      }
    }
  }

  return { blob: new Blob(parts), raw, made };
}

async function analyzeImage(file) {
  const head = new Uint8Array(await file.slice(0, 1024 * 1024).arrayBuffer());
  const dv = new DataView(head.buffer);
  if (ascii(head, 0, 4) === 'RKFW') {
    const rk = await analyzeRkfw(file, head);
    if (rk) return rk;
  }
  const magic = String.fromCharCode(...head.slice(0x200, 0x208));
  if (magic !== 'EFI PART') return { gpt: false, rkfw: false, size: file.size };

  const entriesLba = u64(dv, 0x200 + 72);
  const numEntries = dv.getUint32(0x200 + 80, true);
  const entrySize = dv.getUint32(0x200 + 84, true);
  const base = entriesLba * 512;
  const parts = [];
  const count = Math.min(numEntries, 128);

  for (let i = 0; i < count; i++) {
    const off = base + i * entrySize;
    if (off + 128 > head.length) break;
    if (head[off] === 0 && head[off + 1] === 0) continue;
    const first = u64(dv, off + 32);
    const last = u64(dv, off + 40);
    if (!last) continue;
    parts.push({
      idx: i + 1,
      name: utf16Name(head, off + 56) || '(未命名)',
      first,
      last,
      type: TYPE_NAMES[guidStr(head, off)] || 'other',
    });
  }
  return { gpt: true, size: file.size, parts };
}

function renderRkfw(info) {
  const box = el('parts');
  const kw = el('keepwrap');
  const hint = el('imghint');
  const pwrap = el('preservewrap');

  const keep = el('keepuboot').checked;

  const rows = info.parts.map((p) => {
    const prot = RKFW_PROTECT.indexOf(p.name) >= 0;
    const dim = p.write ? '' : ' class="dim"';
    let act = '—';
    if (p.write) act = (prot && keep) ? '跳过' : '写入';
    return `<tr${dim}>
      <td>${p.idx}</td>
      <td class="nm">${p.name}</td>
      <td>${p.devOff === null ? '—' : hex(p.devOff)}</td>
      <td>${fmt(p.size)}</td>
      <td>${act}</td>
    </tr>`;
  }).join('');

  box.innerHTML = `<table>
    <thead><tr><th>#</th><th>分区</th><th>设备偏移</th><th>大小</th><th>动作</th></tr></thead>
    <tbody>${rows || '<tr><td colspan="5">目录为空</td></tr>'}</tbody>
  </table>`;
  box.classList.add('show');

  el('keeprange').textContent = 'bootloader / uboot / trust（0x8000 – 0x1000000）';
  kw.style.display = 'flex';
  if (pwrap) pwrap.style.display = 'none';
  el('offset').value = '0';
  el('keepuboot').onchange = () => {
    if (imgInfo && imgInfo.rkfw) renderRkfw(imgInfo);
  };

  const wsum = info.parts.filter((p) => p.write && !(keep && RKFW_PROTECT.indexOf(p.name) >= 0))
    .reduce((a, p) => a + p.size, 0);

  hint.textContent = `识别为 RK 打包固件（update.img，${info.parts.length} 项，` +
    `按 parameter.txt 逐区写入，共 ${fmt(wsum)}）。` +
    `package-file / parameter 只是元数据，没有对应分区，所以显示“—”。` +
    (keep
      ? '当前勾选“保留当前 U-Boot”：bootloader/uboot/trust 三段跳过，刷完还是这套网页刷机 U-Boot。'
      : '当前不保留：bootloader/uboot/trust 会一起写进去，刷完重启就是这套安卓（网页刷机随之消失）。');
}

function renderImage(info) {
  const box = el('parts');
  const kw = el('keepwrap');
  const hint = el('imghint');
  const pwrap = el('preservewrap');

  if (info && info.rkfw) { renderRkfw(info); return; }

  if (!info || !info.gpt) {
    box.classList.remove('show');
    box.innerHTML = '';
    if (kw) kw.style.display = 'none';
    if (pwrap) pwrap.style.display = '';
    hint.textContent = info && info.size
      ? `文件 ${fmt(info.size)}，未检测到 GPT 分区表（按普通固件处理）`
      : '';
    return;
  }

  const rows = info.parts.map((p) => `<tr>
      <td>${p.idx}</td>
      <td class="nm">${p.name}</td>
      <td>${hex(p.first * 512)}</td>
      <td>${fmt((p.last - p.first + 1) * 512)}</td>
      <td>${p.type}</td>
    </tr>`).join('');

  box.innerHTML = `<table>
    <thead><tr><th>#</th><th>分区名</th><th>起始</th><th>大小</th><th>类型</th></tr></thead>
    <tbody>${rows || '<tr><td colspan="5">GPT 里没有分区</td></tr>'}</tbody>
  </table>`;
  box.classList.add('show');

  const firstByte = info.parts.length ? info.parts[0].first * 512 : 0x1000000;
  el('keeprange').textContent = `0x8000 – ${hex(firstByte)}`;
  kw.style.display = 'flex';
  if (pwrap) pwrap.style.display = 'none';
  /* 保留与否只看 keepuboot：勾上就送 skip，取消就必须让 preserve 也关掉，
     否则 U-Boot 会对 0x8000… 做读-改-写，镜像自带的引导器永远写不进去 */
  el('preserve').checked = false;
  el('keepuboot').checked = true;
  el('keepuboot').onchange = () => {
    el('preserve').checked = false;
  };

  hint.textContent = `检测到 GPT 整盘镜像（${info.parts.length} 个分区）。` +
    `勾选上面这项就只写分区数据，跳过镜像自带的 idbloader/u-boot.itb，` +
    `继续用当前这套 U-Boot 引导；取消勾选则整盘原样覆盖（会连当前运行的 U-Boot 一起写，刷完就是镜像自带的那套）。`;
}

function loadImage(file) {
  imgInfo = null;
  el('parts').classList.remove('show');
  el('keepwrap').style.display = 'none';
  /* 换镜像先回到「整段照写」，具体保留与否由下面按镜像类型重新决定 */
  el('preserve').checked = false;
  el('imghint').textContent = '正在解析镜像…';
  analyzeImage(file).then((info) => {
    imgInfo = info;
    /* 换文件时给一次默认值：update.img 默认整包刷（引导器也写），
       GPT 整盘镜像默认保留当前 U-Boot。之后由用户自己勾。 */
    el('keepuboot').checked = !info.rkfw;
    renderImage(info);
  }).catch((e) => {
    el('imghint').textContent = '镜像解析失败（' + e.message + '）';
  });
}

function skipSpec(offset) {
  if (!imgInfo || imgInfo.rkfw) return '';
  if (!imgInfo.gpt) return '';
  if (!el('keepuboot').checked) return '';
  if (offset !== 0) return '';
  const start = 0x8000;
  const end = imgInfo.parts.length ? imgInfo.parts[0].first * 512 : 0x1000000;
  if (end <= start) return '';
  return `${hex(start)}:${hex(end - start)}`;
}

/* update.img 的散列映射：文件偏移:长度:设备偏移 */
function mapSpec(override) {
  if (!imgInfo || !imgInfo.rkfw) return '';
  const keep = el('keepuboot').checked;
  const segs = [];

  for (const p of imgInfo.parts) {
    if (!p.write) continue;
    if (keep && RKFW_PROTECT.indexOf(p.name) >= 0) continue;
    const size = override && override.name === p.name ? override.size : p.size;
    segs.push(`${hex(p.fileOff)}:${hex(size)}:${hex(p.devOff)}`);
  }
  return segs.join(',');
}

/* [offset, offset+size) 是否整段落在设备的保护区里 */
function fullyProtected(t, offset, size) {
  const regs = (t.skip || []).slice().sort((a, b) => a[0] - b[0]);
  let cur = offset;
  const end = offset + size;

  for (const [o, l] of regs) {
    if (cur >= end) break;
    if (o > cur) break;
    cur = Math.max(cur, o + l);
  }
  return size > 0 && cur >= end;
}

/* ---------- 设备与状态 ---------- */

function currentTarget() {
  return targets.find((t) => t.id === el('target').value) || null;
}

function renderSkip() {
  const t = currentTarget();
  if (!t) { el('skip').textContent = ''; return; }
  if (!t.skip || !t.skip.length) {
    el('skip').textContent = '该设备没有受保护区，整盘都会被写入';
    return;
  }
  const parts = t.skip.map(([off, len]) => `${hex(off)}…${hex(off + len)} (${fmt(len)})`);
  el('skip').textContent = (t.self ? '当前运行于此设备，将跳过：' : '将跳过：') + parts.join('  ');
}

function renderTargets(data) {
  const sel = el('target');
  const keep = sel.value;
  sel.innerHTML = '';
  targets = data.targets || [];
  allowFull = !!data.allow_full;

  targets.forEach((t) => {
    const o = document.createElement('option');
    o.value = t.id;
    o.textContent = `${t.label}${t.self ? '  ← 当前设备' : ''}`;
    sel.appendChild(o);
  });

  const self = targets.find((t) => t.self);
  if (keep && targets.some((t) => t.id === keep)) sel.value = keep;
  else if (self) sel.value = self.id;

  el('board').innerHTML = `${data.ip || '?'} · rkweb ${data.version || ''} · ` +
    `更新写入 ${allowFull ? '已允许' : '仅保留区模式'} · 共 ${targets.length} 个设备`;

  if (!targets.length) {
    el('board').innerHTML += ' · <span class="err">没有找到可写设备</span>';
  }

  if (!allowFull) el('preserve').checked = true;
  renderSkip();
}

async function refresh() {
  let res;
  try {
    res = await fetch('/api/targets', { cache: 'no-store' });
  } catch (e) {
    log('请求 /api/targets 失败：' + e.message);
    return;
  }
  const text = await res.text();
  let data;
  try {
    data = JSON.parse(text);
  } catch (e) {
    log('接口返回无法解析（HTTP ' + res.status + '，' + text.length + ' 字节）：');
    log(text.slice(0, 400));
    el('board').textContent = '读取设备失败，请把上面的日志发给我';
    return;
  }
  if (!Array.isArray(data.targets)) {
    log('接口缺少 targets 字段：' + text.slice(0, 400));
    return;
  }
  renderTargets(data);
}

function startPolling() {
  stopPolling();
  poll = setInterval(async () => {
    const s = await api('/api/status');
    if (s.error) return;
    el('wrtext').textContent =
      `${s.percent}% · 已写 ${fmt(s.written)} · 跳过 ${fmt(s.skipped)} · ${fmt(s.kibps)}/s`;
    setBar('wrbar', s.percent, s.percent >= 100 && !s.active);
    if (s.err) log('设备端: ' + s.err);
  }, 500);
}

function stopPolling() {
  if (poll) { clearInterval(poll); poll = null; }
}

function busy(on) {
  el('go').disabled = on;
  el('abort').disabled = !on;
  el('file').disabled = on;
  el('target').disabled = on;
}

async function start() {
  const file = el('file').files[0];
  if (!file) { log('请先选择固件文件'); return; }
  const t = currentTarget();
  if (!t) { log('没有可用设备'); return; }

  let offset = 0;
  try {
    const raw = el('offset').value.trim();
    offset = raw ? parseInt(raw, raw.toLowerCase().startsWith('0x') ? 16 : 10) : 0;
  } catch (e) { log('偏移格式不正确'); return; }

  if (!imgInfo) { log('镜像还在解析，稍等一秒再点'); return; }

  let blob = file;
  let map = mapSpec();

  if (imgInfo.rkfw && imgInfo.sparseSuper) {
    el('state').textContent = '展开 super.img';
    log('super.img 是 Android sparse 格式，正在展开为 raw…');
    let sp;
    try {
      sp = await expandSparse(file, imgInfo.sparseSuper.fileOff);
    } catch (e) {
      log('sparse 解析失败：' + e.message);
      el('state').textContent = '';
      return;
    }
    blob = sp.blob;
    map = mapSpec({ name: 'super', size: sp.raw });
    log(`展开完成：${fmt(sp.raw)} raw（上传总量 ${fmt(blob.size)}）`);
  }

  const size = blob.size;
  const skip = skipSpec(offset);
  let preserve = el('preserve').checked ? 1 : 0;
  if (skip || map) preserve = 1;

  if (map) offset = 0;

  el('log').textContent = '';

  /* 整段都在保护区里时保留模式等于什么都不写，直接改成覆盖 */
  if (!skip && !map && preserve && fullyProtected(t, offset, size)) {
    preserve = 0;
    log('写入范围整段落在保护区里（保留模式下等于不写），已自动切换成覆盖');
  }

  /* GPT 整盘镜像：没勾“保留当前 U-Boot”就一定整段覆盖，别让保留模式把引导器挡在外面 */
  if (imgInfo && imgInfo.gpt && !skip && !map && preserve) {
    preserve = 0;
    log('已取消“保留当前 U-Boot”，按整段覆盖写入（含引导器区）');
  }

  if (!skip && !map && !preserve) {
    if (!allowFull) {
      log('当前 U-Boot 的 dts 没开 allow-full-write，无法覆盖它自己：' +
          '请用 Maskrom 刷 loader，或勾上“保留当前 U-Boot”只刷分区');
      return;
    }
    if (!confirm('整盘覆盖会连当前运行的 U-Boot 一起覆盖，板子将改由镜像自带的引导器启动。继续？')) return;
  }

  if (offset + size > t.bytes) { log(`文件超出设备容量（${fmt(t.bytes)}）`); return; }

  const q = new URLSearchParams({
    target: t.id, offset: String(offset), size: String(size),
    preserve: String(preserve), verify: el('verify').checked ? '1' : '0',
  });
  if (skip) q.set('skip', skip);
  if (map) q.set('map', map);

  /* 整包里带着 parameter.txt 时，把布局交给 U-Boot 一起重写 GPT */
  const pspec = imgInfo && imgInfo.pmap ? partsSpec(imgInfo.pmap) : '';
  if (pspec) q.set('parts', pspec);

  log(`开始刷写 ${file.name} → ${t.id} @ ${hex(offset)} (${fmt(size)})`);
  if (skip) log(`保留引导器区：${skip}`);
  else if (!map && !preserve) log('整段覆盖：镜像自带的引导器会替换当前 U-Boot');
  if (map) log(`散列写入 ${map.split(',').length} 段：${map}`);
  busy(true);
  setBar('upbar', 0); setBar('wrbar', 0);
  el('wrtext').textContent = '等待数据…';
  el('state').textContent = '上传中';

  xhr = new XMLHttpRequest();
  xhr.open('POST', '/api/flash?' + q.toString());
  xhr.setRequestHeader('Content-Type', 'application/octet-stream');
  xhr.upload.onprogress = (e) => {
    if (!e.lengthComputable) return;
    const pct = e.loaded / e.total * 100;
    setBar('upbar', pct, pct >= 100);
    el('uptext').textContent = `${pct.toFixed(1)}% · ${fmt(e.loaded)} / ${fmt(e.total)}`;
    el('state').textContent = pct >= 100 ? '收尾中' : '上传中';
  };
  xhr.onload = () => {
    stopPolling();
    busy(false);
    let res = {};
    try { res = JSON.parse(xhr.responseText); } catch (e) {}
    if (res.error) {
      el('state').textContent = '失败';
      log(`失败 ${res.error}: ${res.message}`);
    } else {
      el('state').textContent = res.failed ? '完成但有告警' : '完成';
      log(`完成：写入 ${fmt(res.written)}，跳过 ${fmt(res.skipped)}，用时 ${(res.ms / 1000).toFixed(1)}s`);
      if (res.failed) log('告警：' + (res.err || 'unknown'));
      if (res.sha && !res.sha_ok) log('告警：文件 sha256 与刷入数据不一致');
      setBar('upbar', 100, true);
      setBar('wrbar', 100, true);
    }
    refresh();
  };
  xhr.onerror = () => {
    stopPolling(); busy(false);
    el('state').textContent = '连接中断';
    log('连接中断：板卡仍在写入时不要断电');
    refresh();
  };
  xhr.send(blob);
  startPolling();
}

async function abort() {
  const r = await api('/api/abort', { method: 'POST' });
  log('已请求中止' + (r.error ? '（失败）' : ''));
}

async function reboot() {
  if (xhr && el('go').disabled) {
    if (!confirm('正在刷写中，此时重启会中断写入并可能损坏数据。仍然重启？')) return;
  } else if (!confirm('重启板卡？')) {
    return;
  }
  const r = await api('/api/reboot', { method: 'POST' });
  if (r.error) {
    log('重启失败：' + (r.message || r.error));
    return;
  }
  stopPolling();
  busy(false);
  el('state').textContent = '重启中…';
  log('已下发重启，板卡将在 1 秒内复位');
}

el('target').addEventListener('change', renderSkip);
el('file').addEventListener('change', (e) => {
  const f = e.target.files[0];
  if (f) loadImage(f);
});
el('go').addEventListener('click', start);
el('abort').addEventListener('click', abort);
el('reboot').addEventListener('click', reboot);
refresh();
