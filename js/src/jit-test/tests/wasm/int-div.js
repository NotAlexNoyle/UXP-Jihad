load(libdir + "wasm.js");
const RuntimeError = WebAssembly.RuntimeError;

// 32-bit division with operands the compiler can't know, and with live values
// around it: on ARM without a divide instruction it is a call.

var f = wasmEvalText(`(module
  (func (export "div_s") (param i32) (param i32) (result i32) (i32.div_s (get_local 0) (get_local 1)))
  (func (export "div_u") (param i32) (param i32) (result i32) (i32.div_u (get_local 0) (get_local 1)))
  (func (export "rem_s") (param i32) (param i32) (result i32) (i32.rem_s (get_local 0) (get_local 1)))
  (func (export "rem_u") (param i32) (param i32) (result i32) (i32.rem_u (get_local 0) (get_local 1)))
  (func (export "live") (param i32) (param i32) (param f64) (result f64)
    (f64.add
      (f64.mul (get_local 2) (f64.const 0.5))
      (f64.convert_s/i32
        (i32.add
          (i32.mul (get_local 0) (i32.const 1000))
          (i32.add
            (i32.mul (i32.div_s (get_local 0) (get_local 1)) (i32.const 100))
            (i32.add
              (i32.rem_s (get_local 0) (get_local 1))
              (i32.div_u (i32.rem_u (get_local 0) (get_local 1)) (i32.div_s (get_local 1) (i32.const 2)))))))))
)`).exports;

var values = [0, 1, -1, 2, -2, 3, 7, -7, 10, 100, 0x7fffffff, -0x80000000, -0x7fffffff, 0x10000, 65535, 12345678, -12345678];
for (var a of values) {
    for (var b of values) {
        if (b === 0) {
            for (var n of ["div_s", "div_u", "rem_s", "rem_u"])
                assertErrorMessage(() => f[n](a, b), RuntimeError, /integer divide by zero/);
            continue;
        }
        if (a === -0x80000000 && b === -1) {
            assertErrorMessage(() => f.div_s(a, b), RuntimeError, /integer overflow/);
            assertEq(f.rem_s(a, b), 0);
        } else {
            assertEq(f.div_s(a, b), (a / b) | 0);
            assertEq(f.rem_s(a, b), (a % b) | 0);
        }
        assertEq(f.div_u(a, b), ((a >>> 0) / (b >>> 0)) | 0);
        assertEq(f.rem_u(a, b), ((a >>> 0) % (b >>> 0)) | 0);
    }
}
assertEq(f.live(47, 10, 9), 4.5 + 47000 + 400 + 7 + 1);

// What a 64-bit division consumes is off the operand stack for what follows:
// select takes its type from there, and a block its end.
var g = wasmEvalText(`(module
  (func (export "select") (param i32) (result f32)
    (f32.const 1.5)
    (f32.const 2.5)
    (drop (i64.div_u (i64.extend_u/i32 (get_local 0)) (i64.const 2)))
    (get_local 0)
    (select))
  (func (export "converted") (param i32) (result f32)
    (select (f32.const 1.5)
            (f32.convert_s/i64 (i64.div_s (i64.extend_s/i32 (get_local 0)) (i64.const 2)))
            (get_local 0)))
  (func (export "block") (param i32) (result i32)
    (block (drop (i64.rem_s (i64.extend_s/i32 (get_local 0)) (i64.const 5))))
    (i32.wrap/i64 (i64.add (i64.div_s (i64.extend_s/i32 (get_local 0)) (i64.const 5))
                           (i64.rem_u (i64.extend_u/i32 (get_local 0)) (i64.const 5)))))
)`).exports;
assertEq(g.select(1), 1.5);
assertEq(g.select(0), 2.5);
assertEq(g.converted(1), 1.5);
assertEq(g.converted(0), 0);
assertEq(g.block(23), 7);
