// |jit-test| --enable-streams
// A built-in class finds its prototype by a key kept in six bits of the class: a
// key past them named another class's prototype.
function check(name, make) {
    if (typeof this[name] !== "function")
        return;
    var o = make();
    assertEq(Object.getPrototypeOf(o), this[name].prototype, name);
    assertEq(o instanceof this[name], true, name);
}
check("CountQueuingStrategy", () => new CountQueuingStrategy({highWaterMark: 1}));
check("ByteLengthQueuingStrategy", () => new ByteLengthQueuingStrategy({highWaterMark: 1}));
check("WeakRef", () => new WeakRef({}));
check("Promise", () => new Promise(() => {}));
check("WeakSet", () => new WeakSet());

if (typeof ReadableStream === "function") {
    var controller;
    var stream = new ReadableStream({type: "bytes", start(c) { controller = c; }});
    assertEq(typeof controller.enqueue, "function");
    controller.enqueue(new Uint8Array(1));
    assertEq(Object.getPrototypeOf(stream), ReadableStream.prototype);
    new ReadableStream({start(c) { controller = c; }});
    assertEq(typeof controller.enqueue, "function");
}
if (typeof WebAssembly === "object")
    assertEq(new WebAssembly.LinkError("x") instanceof Error, true);
