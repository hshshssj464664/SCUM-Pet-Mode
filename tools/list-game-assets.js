const fs = require('fs');
const idx = fs.readFileSync(process.argv[2]);   // decrypted primary index (has EncodedPakEntries)
const fdi = fs.readFileSync(process.argv[3]);   // decrypted full directory index
const want = process.argv.slice(4);

let p = 0;
function rdStr(buf) {
  const len = buf.readInt32LE(p); p += 4;
  if (len === 0) return '';
  if (len < 0) { const c = -len; const s = buf.toString('utf16le', p, p + (c - 1) * 2); p += c * 2; return s; }
  const s = buf.toString('utf8', p, p + len - 1); p += len; return s;
}
// primary index: locate the EncodedPakEntries block
function findEncStart(buf) {
  let q = 0;
  const save = p; p = 0;
  rdStr(buf);                       // mount point
  p += 4 + 8;                       // numEntries + pathHashSeed
  p += 4; p += 8 + 8 + 20;          // pathHash bool + off + size + hash
  p += 4; p += 8 + 8 + 20;          // fullDir  bool + off + size + hash
  const count = buf.readInt32LE(p); p += 4;
  p = save;
  return { start: p, count: count };
}
const enc = findEncStart(idx);
console.log(`EncodedPakEntries: ${enc.count} bytes at index+${enc.start}`);

function decode(loc) {
  const o = enc.start + loc;
  return { w0: idx.readUInt32LE(o), off: idx.readUInt32LE(o + 4), size: idx.readUInt32LE(o + 8) };
}

// full directory index
p = 0;
const numDirs = fdi.readInt32LE(p); p += 4;
console.log(`directories = ${numDirs}`);
const found = [];
for (let d = 0; d < numDirs; d++) {
  const dir = rdStr(fdi);
  const numFiles = fdi.readInt32LE(p); p += 4;
  for (let f = 0; f < numFiles; f++) {
    const name = rdStr(fdi);
    const loc = fdi.readInt32LE(p); p += 4;
    const full = dir + name;
    for (const needle of want) if (full.includes(needle)) found.push({ full, loc });
  }
}
console.log(`\nmatched ${found.length}:`);
for (const it of found) {
  const e = decode(it.loc);
  console.log(`  ${it.full}`);
  console.log(`     enc=[0x${e.w0.toString(16)}, ${e.off}, ${e.size}]  payloadAt=${e.off + 53}  end=${e.off + 53 + e.size}`);
}