load(libdir + "wasm.js");

wasmFullPass(`(module
   (func (result i32)
     (return (i32.const 42))
     (i32.add (i32.const 1) (i32.const 0))
     (return (i32.const 2))
     (if (i32.const 3) (drop (i64.const 2)) (drop (i32.const 1)))
     (select (i32.const -5) (i32.const 2) (i32.const 8))
   )
   (export "run" 0)
)`, 42);

// (The text form of a module, which wasmFullPass goes through, has no operator without its operands.)
assertEq(wasmEvalText(`(module
   (func (result i32) (param i32)
     (block
        (br_if 1 (i32.const 41) (get_local 0))
        (br 1 (i32.const 42))
     )
     (unreachable)
     (i32.add)
     (return)
     (if (nop) (nop))
     (select)
   )
   (export "run" 0)
)`).exports.run(0), 42);

// Code that can't be reached is checked by the standard's rules: an operand
// that isn't on the stack may have any type, one that is there has its own.

function good(body) {
    assertEq(WebAssembly.validate(wasmTextToBinary(`(module (func) (func (param i32) (result i32) (local f32) ${body}))`)), true, body);
}
function bad(body, error) {
    wasmFailValidateText(`(module (func) (func (param i32) (result i32) (local f32) ${body}))`, error);
}

good('(unreachable)');
good('(unreachable) (i32.add)');
good('(unreachable) (select)');
good('(unreachable) (drop) (drop)');
good('(unreachable) (i32.const 1) (i32.add)');
good('(return (i32.const 1)) (f32.const 1) (drop)');
good('(br 0 (i32.const 1)) (i32.const 1) (select)');
good('(block i32 (unreachable))');
good('(loop i32 (br 0))');
good('(if i32 (get_local 0) (unreachable) (i32.const 1))');
good('(block (br 0) (i32.add) (drop)) (i32.const 1)');

bad('(unreachable) (f32.const 1)', mismatchError('f32', 'i32'));
bad('(unreachable) (f32.const 1) (i32.eqz)', mismatchError('f32', 'i32'));
bad('(unreachable) (i32.const 1) (f32.const 1) (i32.add)', mismatchError('f32', 'i32'));
bad('(unreachable) (i32.const 1) (f32.const 1) (i32.const 1) (select)', /select operand types must match/);
bad('(unreachable) (i32.const 1) (set_local 1) (i32.const 1)', mismatchError('i32', 'f32'));
bad('(unreachable) (i32.const 1) (i32.const 1)', /unused values not explicitly dropped by end of block/);
bad('(unreachable) (br 9)', /branch depth exceeds current nesting level/);
bad('(unreachable) (block (br_if 0 (f32.const 1)))', mismatchError('f32', 'i32'));
bad('(block (unreachable)) ', mismatchError('void', 'i32'));
bad('(block (br 0) (block (drop))) (i32.const 1)', /popping value from empty stack/);
bad('(if i32 (get_local 0) (unreachable) (f32.const 1))', mismatchError('f32', 'i32'));
bad('(block (br_table 0 1 (i32.const 0) (i32.const 0)))', /type mismatch/);
