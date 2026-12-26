// Frames above one whose rest array Ion recovers: walking past them, and
// leaving them, must end when the first recovered frame is another one.
var g = newGlobal();
g.parent = this;
g.eval("var dbg = new Debugger; function look() { dbg.addDebuggee(parent); var n = 0;" +
       "for (var f = dbg.getNewestFrame(); f; f = f.older) { if (f.arguments) n += f.arguments.length; }" +
       "dbg.removeDebuggee(parent); return n; }");
var N = 2500, when = false;
function peek() { return when ? g.look() : 0; }

function leaf(a, b) { return peek() + (b | 0); }
function middle(p, ...r) { return leaf(...r) + r.length; }
function none(i) { return middle("p"); }

class A { constructor(a, b) { this.seen = peek(); this.a = a; } }
class B extends A { constructor(...r) { super(...r); this.n = r.length; } }
class C extends B {}
function made(i) { var c = new C(i); return c.n * 1000 + (c.a === i); }

for (var f of [none, made]) {
    for (var i = 0; i < N; i++) {
        when = i === N - 10;
        var r = f(i);
        if (!when)
            assertEq(r, f === none ? 0 : 1001);
    }
}
