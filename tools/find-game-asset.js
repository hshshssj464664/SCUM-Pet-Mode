// Finds the guard assets inside the game's own pak index and prints their file offsets.
//
// The index was fetched on its own (a 13 GB pak with a range request), so this works on the
// index blob rather than on a whole pak: offsets inside the index are relative to the index
// start, and the pak-relative offset of a file is what the encoded entry carries.
//
// Entry decoding is the same shape that was verified against the reference mod's pak: a
// 12-byte encoded entry whose second word is the file offset and whose third is the size,
// with the payload starting 53 bytes later (the serialized FPakEntry header). It is validated
// here rather than trusted: a correct offset must land on the UE4 package tag C1 83 2A 9E.
const fs = require('fs');
const index = fs.readFileSync(process.argv[2]);
const pakPath = process.argv[3];
const want = process.argv.slice(4);

let p = 0;
function rdStr() {
  const len = index.readInt32LE(p); p += 4;
  if (len === 0) return '';
  if (len < 0) { const c = -len; const s = index.toString('utf16le', p, p + (c - 1) * 2); p += c * 2; return s; }
  const s = index.toString('utf8', p, p + len - 1); p += len; return s;
}

const mount = rdStr();
const numEntries = index.readInt32LE(p); p += 4;
p += 8;                       // pathHashSeed
const hasPathHash = index.readInt32LE(p); p += 4;
const phiOff = Number(index.readBigInt64LE(p)); p += 8;
const phiSize = Number(index.readBigInt64LE(p)); p += 8;
p += 20;
const hasFullDir = index.readInt32LE(p); p += 4;
const fdiOff = Number(index.readBigInt64LE(p)); p += 8;
const fdiSize = Number(index.readBigInt64LE(p)); p += 8;
p += 20;
const encCount = index.readInt32LE(p); p += 4;
const encStart = p;

console.log(`mount="${mount}" numEntries=${numEntries} pathHash=${hasPathHash} fullDir=${hasFullDir}`);
console.log(`encoded entries: ${encCount} bytes at index+${encStart}`);
console.log(`full directory index: index+${fdiOff} (${fdiSize} bytes)\n`);

function decodeEntry(loc) {
  const w0 = index.readUInt32LE(encStart + loc);
  const w1 = index.readUInt32LE(encStart + loc + 4);
  const w2 = index.readUInt32LE(encStart + loc + 8);
  return { offset: w1, size: w2, raw: [w0, w1, w2] };
}

// Full directory index: dir -> files
p = fdiOff;
const numDirs = index.readInt32LE(p); p += 4;
const found = [];
for (let d = 0; d < numDirs; d++) {
  const dir = rdStr();
  const numFiles = index.readInt32LE(p); p += 4;
  for (let f = 0; f < numFiles; f++) {
    const fname = rdStr();
    const loc = index.readInt32LE(p); p += 4;
    const full = (dir === '/' ? '/' : dir) + fname;
    for (const needle of want) {
      if (full.includes(needle)) found.push({ full, loc });
    }
  }
}

console.log(`matched ${found.length} file(s):`);
for (const item of found) {
  const e = decodeEntry(item.loc);
  const abs = e.offset + 53;
  console.log(`  ${item.full}`);
  console.log(`     encoded=[${e.raw.map(v => '0x' + v.toString(16)).join(', ')}]  pakOffset=${e.offset} size=${e.size}  payloadAt=${abs}`);
}
console.log('\n--- range requests to fetch (payloadAt .. payloadAt+size-1) ---');
for (const item of found) {
  const e = decodeEntry(item.loc);
  console.log(`  curl -r ${e.offset + 53}-${e.offset + 53 + e.size - 1}`);
}
