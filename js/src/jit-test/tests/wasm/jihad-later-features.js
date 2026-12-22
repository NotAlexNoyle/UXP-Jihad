// Jihad (T-755): the marks beside a refusal's error change nothing a page sees: the same CompileError for a module that
// needs a later feature, with its bytes at any size, and validate() says false.
load(libdir + "asserts.js");
if (typeof WebAssembly !== "undefined") {
    let mods = [
        [1, 4, 1, 0x60, 0, 1, 0x7b],                                              // a v128 result
        [1, 6, 1, 0x60, 0, 2, 0x7f, 0x7f],                                        // two results
        [5, 3, 1, 4, 1],                                                          // a 64-bit memory
        [1, 4, 1, 0x60, 0, 0, 3, 2, 1, 0, 10, 7, 1, 5, 0, 0xfc, 0, 0x1a, 0x0b],   // a prefixed opcode
        [1, 4, 1, 0x60, 0, 0, 3, 2, 1, 0, 10, 7, 1, 5, 0, 0x02, 0x7b, 0x0b, 0x0b] // a block of a later type
    ];
    for (let m of mods) {
        for (let pad of [0, 1100]) {
            let b = [0, 97, 115, 109, 1, 0, 0, 0];
            if (pad)
                b.push(0, (pad & 127) | 128, pad >> 7, 1, 112, ...new Array(pad - 2).fill(0));
            b = new Uint8Array(b.concat(m));
            assertEq(WebAssembly.validate(b), false);
            assertThrowsInstanceOf(() => new WebAssembly.Module(b), WebAssembly.CompileError);
        }
    }
}
