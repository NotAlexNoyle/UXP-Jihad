// WebAssembly names are UTF-8 and may hold a NUL; a memory may declare 65536
// pages; an exported global may take its value from an imported one.
load(libdir + "wasm.js");

const bytes = (...parts) => new Uint8Array([0, 0x61, 0x73, 0x6d, 1, 0, 0, 0].concat(...parts));

// Two exports of one function, named "" and "\0".
const two = new WebAssembly.Instance(new WebAssembly.Module(bytes(
    [1, 4, 1, 0x60, 0, 0], [3, 2, 1, 0], [7, 8, 2, 0, 0, 0, 1, 0, 0, 0], [10, 4, 1, 2, 0, 0x0b]))).exports;
assertEq(Object.getOwnPropertyNames(two).length, 2);
assertEq(typeof two[""], "function");
assertEq(typeof two["\0"], "function");

// An import's name with a NUL inside is looked up whole.
const imp = new WebAssembly.Module(bytes([1, 4, 1, 0x60, 0, 0], [2, 9, 1, 1, 0x6d, 3, 0x61, 0, 0x62, 0, 0]));
assertEq(WebAssembly.Module.imports(imp)[0].name, "a\0b");
new WebAssembly.Instance(imp, {m: {"a\0b": () => {}}});
assertErrorMessage(() => new WebAssembly.Instance(imp, {m: {a: () => {}}}), WebAssembly.LinkError, /not a Function/);

// A name past ASCII in an error message.
const accent = new WebAssembly.Module(bytes([1, 4, 1, 0x60, 0, 0], [2, 8, 1, 1, 0x6d, 2, 0xc3, 0xa9, 0, 0]));
assertErrorMessage(() => new WebAssembly.Instance(accent, {m: {}}), WebAssembly.LinkError, /'\u00e9' is not a Function/);

// Names that are not UTF-8: a lone continuation, an overlong NUL, a surrogate, past U+10FFFF, cut short.
for (let name of [[0x80], [0xc0, 0x80], [0xed, 0xa0, 0x80], [0xf4, 0x90, 0x80, 0x80], [0xe2, 0x82]])
    assertEq(WebAssembly.validate(bytes([0, name.length + 1, name.length], name)), false);
for (let name of [[0], [0xc2, 0x80], [0xed, 0x9f, 0xbf], [0xf4, 0x8f, 0xbf, 0xbf], [0xe2, 0x82, 0xac]])
    assertEq(WebAssembly.validate(bytes([0, name.length + 1, name.length], name)), true);

new WebAssembly.Memory({initial: 1, maximum: 65536});
assertErrorMessage(() => new WebAssembly.Memory({initial: 1, maximum: 65537}), RangeError, /bad Memory maximum size/);

// This crashed the process.
const source = new WebAssembly.Module(bytes([2, 9, 1, 2, 0x47, 0x31, 1, 0x67, 3, 0x7f, 0], [6, 6, 1, 0x7f, 0, 0x23, 0, 0x0b], [7, 5, 1, 1, 0x67, 3, 1]));
assertEq(new WebAssembly.Instance(source, {G1: {g: 5}}).exports.g, 5);
