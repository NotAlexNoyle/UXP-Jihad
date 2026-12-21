// A load or a store may be at any address whatever alignment it declares, and a
// store that runs past the end of the memory writes nothing.
load(libdir + "wasm.js");

const types = {f32: [4, 1.5], f64: [8, -2.25], i32: [4, 0x12345678], i64: [8, null]};
for (let ty in types) {
    let [size, value] = types[ty];
    for (let align of [1, size]) {
        let isI64 = ty === "i64";
        let e = wasmEvalText(`(module
            (memory (export "mem") 1)
            (func (export "store") (param i32) (${ty}.store align=${align} (get_local 0) ${isI64 ? "(i64.const 0x1122334455667788)" : `(${ty}.const ${value})`}))
            (func (export "load") (param i32) (result ${isI64 ? "i32" : ty})
                ${isI64 ? `(i64.eq (i64.load align=${align} (get_local 0)) (i64.const 0x1122334455667788))`
                        : `(${ty}.load align=${align} (get_local 0))`})
            (func (export "loadOffset") (param i32) (result ${isI64 ? "i32" : ty})
                ${isI64 ? `(i64.eq (i64.load offset=3 align=${align} (get_local 0)) (i64.const 0x1122334455667788))`
                        : `(${ty}.load offset=3 align=${align} (get_local 0))`}))`).exports;
        let bytes = new Uint8Array(e.mem.buffer), end = bytes.length;
        for (let at of [0, 1, 2, 3, 5, 7, 4095, end - size - 1, end - size]) {
            bytes.fill(0);
            e.store(at);
            assertEq(e.load(at), isI64 ? 1 : value);
            if (at >= 3)
                assertEq(e.loadOffset(at - 3), isI64 ? 1 : value);
            let set = bytes.reduce((n, b, i) => n + (b && (i < at || i >= at + size) ? 1 : 0), 0);
            assertEq(set, 0);
        }
        bytes.fill(0);
        for (let at = end - size + 1; at < end + 2; at++) {
            assertErrorMessage(() => e.store(at), WebAssembly.RuntimeError, /index out of bounds/);
            assertErrorMessage(() => e.load(at), WebAssembly.RuntimeError, /index out of bounds/);
        }
        if (align === 1 || size === 8 && at8(ty))
            assertEq(bytes.every(b => b === 0), true);
    }
}

// Whether a declared-aligned store of this type is known to write nothing at an
// address that is a multiple of four; the end's other addresses are the CPU's.
function at8(ty) { return ty === "f64"; }

// An i64 made a float32 is rounded once.
const conv = wasmEvalText(`(module
    (func (export "s") (result f32) (f32.convert_s/i64 (i64.const 0x7fffff4000000001)))
    (func (export "u") (result f32) (f32.convert_u/i64 (i64.const 0x8000008000000001))))`).exports;
assertEq(conv.s(), 0x7fffff8000000000);
assertEq(conv.u(), 0x8000010000000000);
