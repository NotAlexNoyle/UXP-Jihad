// A first memory the system cannot give is a RangeError, thrown or as a rejection (it was "out of memory", a bare string).
// A 32-bit process cannot hold several memories of nearly 2 GB; where there is room for them nothing is refused.
load(libdir + "wasm.js");
var bytes = wasmTextToBinary('(module (memory 32767) (func (export "f") (result i32) (current_memory)))');
var kept = [], errors = [];
for (var i = 0; i < 3; i++) {
    try { kept.push(new WebAssembly.Memory({initial: 32767})); } catch (e) { errors.push(e); }
    try { kept.push(new WebAssembly.Instance(new WebAssembly.Module(bytes))); } catch (e) { errors.push(e); }
}
for (var e of errors)
    assertEq(e instanceof RangeError, true);
if (getBuildConfiguration()["pointer-byte-size"] == 4)
    assertEq(errors.length > 0, true);
