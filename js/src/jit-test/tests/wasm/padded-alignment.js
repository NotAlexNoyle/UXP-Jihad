// A memory access's alignment is a LEB128 number and may be padded, as its offset may (WebAssembly 1.0, 5.4.4).
load(libdir + "wasm.js");
function mod(op, align, type) {
    var body = [0, 0x20, 0, op].concat(align, [0x80, 0x80, 0, 0x0b]);
    return new Uint8Array([0, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
                           1, 6, 1, 0x60, 1, 0x7f, 1, type,          // (i32) -> type
                           3, 2, 1, 0,
                           5, 3, 1, 0, 1,                            // one page
                           7, 9, 2, 1, 0x66, 0, 0, 1, 0x6d, 2, 0,    // "f", "m"
                           10, body.length + 2, 1, body.length].concat(body));
}
function run(bytes) {
    assertEq(WebAssembly.validate(bytes), true);
    var e = new WebAssembly.Instance(new WebAssembly.Module(bytes)).exports;
    new Uint8Array(e.m.buffer).set([1, 2, 3, 4], 8);
    return e.f(8);
}
for (var align of [[2], [0x82, 0], [0x82, 0x80, 0x80, 0x80, 0], [0x80, 0]])
    assertEq(run(mod(0x28, align, 0x7f)), 0x04030201);
// more than the access's own, padded or not, and a number that does not end
for (var align of [[3], [0x83, 0], [0xa0, 0], [0x82, 0x80, 0x80, 0x80, 0x80, 0]]) {
    assertEq(WebAssembly.validate(mod(0x28, align, 0x7f)), false);
    assertErrorMessage(() => new WebAssembly.Module(mod(0x28, align, 0x7f)), WebAssembly.CompileError, /./);
}
