import assert from "node:assert/strict";
import { readFileSync } from "node:fs";

const [, , arm32Path, arm64Path, cryptoPath] = process.argv;
assert(arm32Path && arm64Path && cryptoPath, "Pass the ARM32, ARM64, and ARM64 crypto unit paths");

const context = 0x100;
const state = context + 64;
const iotlb = 0x10000;
const faultStatus = 9; // SwiftVM NativeExit::MemoryFault
const targetAddress = 0xf1234000;
const guardAddress = targetAddress + 4096;
const readonlyAddress = guardAddress + 4096;
const stackBottom = 0x90001000;
const stackTop = stackBottom + 4096;
const sentinel = 0xfffffffcn;

for (const [arch, path, spOffset, lrOffset, pcOffset] of [
  ["ARM32", arm32Path, 104, 112, 128],
  ["ARM64", arm64Path, 248, 240, 256],
]) {
  const code = readFileSync(path);
  assert(WebAssembly.validate(code), `${arch} unit must validate`);
  const module = new WebAssembly.Module(code);
  const memory = new WebAssembly.Memory({ initial: 65 });
  const view = new DataView(memory.buffer);
  // A miss entry forces the runtime to resolve permissions and access via callbacks.
  new Uint8Array(memory.buffer).fill(0xff, iotlb);
  view.setUint32(context + 48, iotlb, true);
  view.setUint32(context + 52, iotlb, true);

  const stack = new DataView(new ArrayBuffer(stackTop - stackBottom));
  const onStack = (address) => address >= stackBottom && address + 4 <= stackTop;
  let value = 37;
  let reads = 0;
  let writes = 0;
  const fault = (address) => {
    view.setUint32(context + 28, faultStatus, true);
    view.setBigUint64(context + 32, BigInt(address), true);
  };
  const instance = new WebAssembly.Instance(module, {
    svm: {
      guest_mem: memory,
      mmu_read32(ctx, address) {
        assert.equal(ctx, context);
        address >>>= 0;
        if (onStack(address)) return stack.getUint32(address - stackBottom, true);
        ++reads;
        if (address === targetAddress) return value;
        if (address === readonlyAddress) return 17;
        if (address === guardAddress) {
          fault(address);
          return 0;
        }
        assert.fail(`Unexpected read at 0x${address.toString(16)}`);
      },
      mmu_write32(ctx, address, result) {
        assert.equal(ctx, context);
        address >>>= 0;
        if (onStack(address)) {
          stack.setUint32(address - stackBottom, result, true);
          return;
        }
        ++writes;
        if (address === targetAddress) value = result;
        else fault(address);
      },
    },
  });
  const run = (address) => {
    view.setUint32(context + 28, 0, true);
    view.setBigUint64(context + 32, 0n, true);
    view.setBigUint64(state, BigInt(address), true);
    view.setBigUint64(state + 8, 5n, true);
    view.setBigUint64(state + spOffset, BigInt(stackTop), true);
    view.setBigUint64(state + lrOffset, sentinel, true);
    return instance.exports.run(context);
  };

  assert.equal(run(targetAddress), 0n);
  assert.equal(view.getBigUint64(state, true), 42n);
  assert.equal(view.getBigUint64(state + pcOffset, true), sentinel);
  assert.equal(value, 42);
  assert.equal(reads, 1);
  assert.equal(writes, 1);
  assert.equal(view.getUint32(context + 28, true), 0);

  assert.equal(run(guardAddress), 0n);
  assert.equal(view.getUint32(context + 28, true), faultStatus);
  assert.equal(view.getBigUint64(context + 32, true), BigInt(guardAddress));
  assert.equal(reads, 2);
  assert.equal(writes, 1);

  assert.equal(run(readonlyAddress), 0n);
  assert.equal(view.getUint32(context + 28, true), faultStatus);
  assert.equal(view.getBigUint64(context + 32, true), BigInt(readonlyAddress));
  assert.equal(reads, 3);
  assert.equal(writes, 2);

  if (arch === "ARM64") {
    const highAddress = (1n << 32n) + BigInt(targetAddress);
    assert.equal(run(highAddress), 0n);
    assert.equal(view.getUint32(context + 28, true), faultStatus);
    assert.equal(view.getBigUint64(context + 32, true), highAddress);
    assert.equal(reads, 3);
    assert.equal(writes, 2);
  }
  console.log(`${arch} ${code.length} bytes validated and executed on Node ${process.version}`);
}

function gfMultiply(a, b) {
  let result = 0;
  while (b) {
    if (b & 1) result ^= a;
    a = (a << 1) ^ (a & 0x80 ? 0x11b : 0);
    b >>>= 1;
  }
  return result;
}

const sbox = Uint8Array.from({ length: 256 }, (_, byte) => {
  // Invert modulo the AES polynomial using x^254 and apply the affine map.
  let power = byte, inverse = 1;
  for (let exponent = 254; exponent; exponent >>>= 1) {
    if (exponent & 1) inverse = gfMultiply(inverse, power);
    power = gfMultiply(power, power);
  }
  const rotate = n => (inverse << n) | (inverse >>> (8 - n));
  return 0x63 ^ inverse ^ rotate(1) ^ rotate(2) ^ rotate(3) ^ rotate(4);
});
const inverseSbox = new Uint8Array(256);
sbox.forEach((value, index) => { inverseSbox[value] = index; });

function aesRound(left, right, inverse) {
  const table = inverse ? inverseSbox : sbox;
  return Uint8Array.from(left, (_, lane) => {
    const row = lane % 4, column = lane >>> 2;
    const source = 4 * ((column + (inverse ? -row : row)) & 3) + row;
    return table[left[source] ^ right[source]];
  });
}

function mixColumns(input, factors) {
  return Uint8Array.from(input, (_, lane) => {
    const column = lane & ~3, row = lane % 4;
    return factors.reduce((sum, factor, index) =>
      sum ^ gfMultiply(input[column + ((row + index) & 3)], factor), 0);
  });
}

function polynomialMultiply(left, right) {
  let result = 0n;
  for (let bit = 0n; bit < 64n; ++bit) {
    if ((right >> bit) & 1n) result ^= left << bit;
  }
  return result;
}

const rotateRight = (value, bits) => (value >>> bits) | (value << (32 - bits));
const sigma0 = x => rotateRight(x, 7) ^ rotateRight(x, 18) ^ (x >>> 3);
const sigma1 = x => rotateRight(x, 17) ^ rotateRight(x, 19) ^ (x >>> 10);

function shaRounds(abcd, efgh, schedule) {
  let [a, b, c, d] = abcd;
  let [e, f, g, h] = efgh;
  for (const word of schedule) {
    const t1 = h + word + ((e & f) ^ (~e & g)) + (rotateRight(e, 6) ^ rotateRight(e, 11) ^ rotateRight(e, 25));
    const t2 = ((a & b) ^ (a & c) ^ (b & c)) + (rotateRight(a, 2) ^ rotateRight(a, 13) ^ rotateRight(a, 22));
    [a, b, c, d, e, f, g, h] = [(t1 + t2) >>> 0, a, b, c, (d + t1) >>> 0, e, f, g];
  }
  return [[a, b, c, d], [e, f, g, h]];
}

const cryptoModule = new WebAssembly.Module(readFileSync(cryptoPath));
assert.deepEqual(WebAssembly.Module.imports(cryptoModule), [{ module: "svm", name: "guest_mem", kind: "memory" }]);
const cryptoMemory = new WebAssembly.Memory({ initial: 1 });
const cryptoView = new DataView(cryptoMemory.buffer);
const cryptoRun = new WebAssembly.Instance(cryptoModule, { svm: { guest_mem: cryptoMemory } }).exports.run;
const registers = Array.from({ length: 26 }, (_, i) =>
  new Uint8Array(cryptoMemory.buffer, state + 272 + 16 * i, 16));
const readLane = (register, high) => cryptoView.getBigUint64(registers[register].byteOffset + (high ? 8 : 0), true);
const readProduct = register => readLane(register, false) | (readLane(register, true) << 64n);
const readWords = register => Array.from({ length: 4 }, (_, lane) =>
  cryptoView.getUint32(registers[register].byteOffset + lane * 4, true));
const mix = [2, 3, 1, 1], inverseMix = [14, 11, 13, 9];
let seed = 0x1bbb0e34;
function randomByte() {
  seed ^= seed << 13;
  seed ^= seed >>> 17;
  seed ^= seed << 5;
  return seed & 0xff;
}

cryptoView.setBigUint64(state + 240, sentinel, true);
const exhaustive = 256, random = 12_000;
for (let vector = 0; vector < exhaustive + random; ++vector) {
  for (const register of registers) {
    for (let lane = 0; lane < register.length; ++lane) register[lane] = randomByte();
  }
  // Present every byte in every MixColumns lane and every post-key S-box lane.
  if (vector < exhaustive) {
    for (let lane = 0; lane < 16; ++lane) {
      const byte = (vector + 17 * lane) & 255;
      registers[0][lane] = registers[1][lane] ^ byte;
      registers[2][lane] = registers[3][lane] ^ byte;
      registers[5][lane] = registers[7][lane] = byte;
    }
  }
  const expect = [
    [0, aesRound(registers[0], registers[1], false)],
    [2, aesRound(registers[2], registers[3], true)],
    [4, mixColumns(registers[5], mix)],
    [6, mixColumns(registers[7], inverseMix)],
    [12, aesRound(registers[12], registers[12], false)],
    [13, aesRound(registers[13], registers[13], true)],
    [14, mixColumns(registers[14], mix)],
    [15, mixColumns(registers[15], inverseMix)],
  ];
  const low = polynomialMultiply(readLane(8, false), readLane(9, false));
  const high = polynomialMultiply(readLane(10, true), readLane(11, true));
  const message = readWords(18);
  const schedule0 = [...readWords(21), readWords(22)[0]];
  const original1 = readWords(23), input1 = readWords(24), input2 = readWords(25);
  const schedule1 = original1.map((word, i) => (word + (i === 3 ? input2[0] : input1[i + 1])) >>> 0);
  for (let i = 0; i < 4; ++i) {
    schedule1[i] = (schedule1[i] + sigma1(i < 2 ? input2[i + 2] : schedule1[i - 2])) >>> 0;
  }
  const sha = [
    [16, shaRounds(readWords(16), readWords(17), message)[0]],
    [19, shaRounds(readWords(20), readWords(19), message)[1]],
    [21, schedule0.slice(0, 4).map((word, i) => (word + sigma0(schedule0[i + 1])) >>> 0)],
    [23, schedule1],
  ];
  assert.equal(cryptoRun(context), 0n);
  for (const [register, expected] of expect) assert.deepEqual(registers[register], expected);
  for (const [register, expected] of sha) assert.deepEqual(readWords(register), expected, `SHA-256 v${register}`);
  assert.equal(readProduct(8), low, `PMULL vector ${vector}`);
  assert.equal(readProduct(11), high, `PMULL2 vector ${vector}`);
}
console.log(`ARM64 AES, PMULL, and SHA-256 matched ${exhaustive + random} reference vectors per instruction with no function imports`);
