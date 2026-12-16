// Deterministic AArch64 differential workload. Each loop runs long enough to
// cross the JIT admission threshold before recording the architectural state.
// Use several independent streams. Generate high bits too, so W operations
// see source registers with both zero and nonzero upper halves.
export const traceSeeds = [0x39a40c55, 0x9137cedb, 0xaa1e39b7, 0x578fa013];
export const trialsPerSeed = 16;
export const snapshotBytes = 784;

function randomLoops(lines, save, seed) {
  const random = (n) => {
    seed ^= seed << 13;
    seed ^= seed >>> 17;
    seed ^= seed << 5;
    return (seed >>> 0) % n;
  };
  const pick = (items) => items[random(items.length)];
  const cond = () =>
    pick(["eq", "ne", "cs", "cc", "mi", "pl", "vs", "vc", "hi", "ls", "ge", "lt", "gt", "le"]);
  const ops = [
    "adds",
    "subs",
    "adc",
    "adcs",
    "sbc",
    "sbcs",
    "eor",
    "bic",
    "ands",
    "mul",
    "udiv",
    "sdiv",
    "ror",
    "asr",
    "lsl",
    "lsr",
  ];
  for (let trial = 0; trial < trialsPerSeed; ++trial) {
    for (let i = 0; i < 30; ++i) {
      if (i % 3 === 0) {
        lines.push(`mov x${i},#${pick(["0", "1", "-1", "0x80000000", "0x8000000000000000"])}`);
      } else {
        lines.push(`mov x${i},#${random(65536)}`);
        for (const shift of [16, 32, 48]) lines.push(`movk x${i},#${random(65536)},lsl #${shift}`);
      }
    }
    lines.push("mov x30,#1024", "cmp x0,x1", "1:");
    for (let i = 0; i < 48; ++i) {
      const size = random(2) ? "w" : "x";
      const bits = size === "w" ? 32 : 64;
      const reg = () => size + random(30);
      const src = () => (random(12) ? reg() : size + "zr");
      switch (random(16)) {
        case 0:
          lines.push(`${pick(["rbit", "cls", "clz", "rev", "rev16"])} ${reg()},${src()}`);
          break;
        case 1:
          lines.push(
            `${pick(["smaddl", "umaddl", "smsubl", "umsubl"])} x${random(30)},w${random(30)},w${random(30)},x${random(30)}`,
          );
          break;
        case 2:
          lines.push(
            `${pick(["ccmp", "ccmn"])} ${src()},${random(2) ? src() : "#" + random(32)},#${random(16)},${cond()}`,
          );
          break;
        case 3:
          lines.push(`${pick(["csel", "csinc", "csinv", "csneg"])} ${reg()},${src()},${src()},${cond()}`);
          break;
        case 4:
          lines.push(`${pick(["sbfm", "ubfm", "bfm"])} ${reg()},${src()},#${random(bits)},#${random(bits)}`);
          break;
        case 5:
          lines.push(`extr ${reg()},${src()},${src()},#${random(bits)}`);
          break;
        case 6:
          lines.push(
            `${pick(["adds", "subs"])} ${reg()},${reg()},w${random(30)},${pick(["sxtb", "uxtb", "sxth", "uxth", "sxtw", "uxtw"])} #${random(5)}`,
          );
          break;
        case 7:
          lines.push(`${pick(["smulh", "umulh"])} x${random(30)},x${random(30)},x${random(30)}`);
          break;
        case 8:
          lines.push(`${pick(["madd", "msub"])} ${reg()},${src()},${src()},${src()}`);
          break;
        case 9:
          lines.push(
            `${pick(["adds", "subs", "ands", "eon", "bics"])} ${reg()},${src()},${src()},${pick(["lsl", "lsr", "asr"])} #${random(bits)}`,
          );
          break;
        default:
          lines.push(`${pick(ops)} ${reg()},${src()},${src()}`);
      }
    }
    lines.push("sub x30,x30,#1", "cbnz x30,1b");
    save();
  }
}

export function traces(seeds = traceSeeds) {
  const lines = [".text", ".global _start", "_start:", "sub sp,sp,#800"];
  function save() {
    for (let i = 0; i < 30; i += 2) lines.push(`stp x${i},x${i + 1},[sp,#${8 * i}]`);
    lines.push("str x30,[sp,#240]", "mrs x0,nzcv", "mrs x1,fpsr", "stp x0,x1,[sp,#248]");
    for (let i = 0; i < 32; ++i) lines.push(`str q${i},[sp,#${272 + 16 * i}]`);
    lines.push(
      "str xzr,[sp,#264]",
      "mov x0,#1",
      "mov x1,sp",
      `mov x2,#${snapshotBytes}`,
      "mov x8,#64",
      "svc #0",
    );
  }
  for (let i = 0; i < 32; ++i) lines.push(`movi v${i}.16b,#${i}`);
  for (const seed of seeds) randomLoops(lines, save, seed);
  // Signed overflow and zero divisors, sign extension, and a literal that
  // changes under a compiled trace. Its value must be read at execution time.
  lines.push(
    "mov x0,#-1",
    "mov x1,#0x8000000000000000",
    "mov x2,#0x80000000",
    "adr x3,data",
    "mov w4,#1024",
    "1:",
    "sdiv x5,x1,x0",
    "sdiv w6,w2,w0",
    "udiv w7,w2,wzr",
    "sdiv x8,x1,xzr",
    "ldrsb w9,[x3]",
    "ldrsb x10,[x3]",
    "ldrsh w11,[x3]",
    "ldrsh x12,[x3]",
    "ldrsw x13,[x3]",
    "ldrsw x14,data",
    "ldr w15,data",
    "ldr q0,data",
    "sub w16,w15,#1",
    "str w16,[x3]",
    "cmp x0,x0",
    "adcs x17,x0,x0",
    "sbcs w18,w0,w0",
    "sub w4,w4,#1",
    "cbnz w4,1b",
  );
  save();
  // After warm-up, move the guarded access from a cached page to a cold
  // page or across a boundary, or reverse a conditional branch prediction.
  for (const exit of ["miss", "cross", "branch"]) {
    for (let at = 0; at < 8; ++at) {
      lines.push(
        "adr x0,data",
        "mov x1,x0",
        "add x2,x0,#4096",
        exit === "cross" ? "sub x2,x2,#3" : `add x2,x2,#${at + 1},lsl #12`,
        "mov x3,#-1",
        "mov x4,#513",
        "mov x5,#1",
        "mov x6,#7",
        "mov x7,#-1",
        "cmp x5,x6",
        "1:",
      );
      for (let i = 0; i < 8; ++i) {
        if (at === i) lines.push(exit === "branch" ? "cbz x5,2f" : "ldr x6,[x1]");
        lines.push("adcs w3,w3,w7", "adcs x7,x7,x6");
      }
      lines.push("sub x4,x4,#1", "cmp x4,#1", "csel x1,x2,x0,eq", "cset x5,ne", "cbnz x4,1b", "2:");
      save();
    }
  }
  // Exercise the native scalar fast path with IXC already sticky.
  lines.push(
    "mov x0,#16",
    "msr fpsr,x0",
    "mov x1,#537",
    "mov x2,#4096",
    "1:",
    "eor x1,x1,x1,lsl #13",
    "eor x1,x1,x1,lsr #7",
    "eor x1,x1,x1,lsl #17",
    "ror x3,x1,#27",
    "fmov d0,x1",
    "fmov d1,x3",
  );
  for (const size of ["s", "d"]) {
    for (const op of ["fadd", "fsub", "fmul", "fdiv", "fsqrt"]) {
      lines.push(
        `${op} ${size}2,${size}0` + (op === "fsqrt" ? "" : "," + size + "1"),
        "fmov x4,d2",
        "eor x5,x4,x5,ror #7",
      );
    }
  }
  lines.push("subs x2,x2,#1", "b.ne 1b");
  save();
  lines.push(
    "mov x0,#42",
    "mov x8,#93",
    "svc #0",
    ".data",
    ".balign 4096",
    "data:",
    ".word 0x8000ffff",
    ".space 8188",
    ".rept 8",
    ".quad 0x4242424242424242",
    ".space 4088",
    ".endr",
  );
  return lines.join("\n") + "\n";
}
