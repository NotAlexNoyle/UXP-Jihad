// |jit-test| --wasm-always-baseline; slow
load(libdir + "wasm.js");

if (!('oomTest' in this))
    quit();

// The baseline compiler, out of memory at every point it asks for some.
var bin = wasmTextToBinary(`(module
  (func (param i32) (param i64) (result i32)
    (block $a (loop $b
      (if (get_local 0) (br $a) (drop (i32.div_s (get_local 0) (i32.const 3))))
      (drop (i64.div_u (get_local 1) (i64.const 3)))
      (br_table $a $b $a (get_local 0))))
    (i32.trunc_s/f64 (f64.convert_s/i64 (get_local 1)))))`);
oomTest(() => { try { new WebAssembly.Module(bin); } catch (e) {} });
