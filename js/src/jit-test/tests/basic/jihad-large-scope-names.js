// Jihad (T-666): the names of a large scope are kept by a table for the functions compiled inside it (vm/Caches.h,
// LargeScopeNamesCache). Each way a name can stand in such a scope must be found as the search from its start found it.
function big(n, before, after) {
    var s = before;
    for (var i = 0; i < n; i++) s += "var v" + i + " = " + i + ";";
    return s + after;
}
// each inner function is compiled at its first call, against the outer scope
var inner = "";
for (var i = 0; i < 500; i++) inner += "function f" + i + "() { return v" + i + " + (v" + (499 - i) + " += 0); }";
var r = new Function(big(500, "", inner + "return [" + Array.from({length: 500}, (_, i) => "f" + i).join() + "];"))();
for (var k = 0; k < 3; k++) { r.forEach((f, i) => assertEq(f(), 499)); gc(); }

// duplicate parameters: the last counts; also when it is one of many
var many = Array.from({length: 100}, (_, i) => "p" + i).join();
assertEq(new Function("a," + many + ",a,b", "return function () { return [a, p0, p99, b].join(); }")("first", ...Array.from({length: 100}, (_, i) => i), "last", "b")(), "last,0,99,b");
// parameters with expressions, destructured ones, and a var of a parameter's name
assertEq(new Function("{x}, y = 7, " + many, "var y; return function () { return x + y + p99; }")({x: 1}, undefined, ...Array.from({length: 100}, (_, i) => i))(), 107);
assertEq(new Function("{x}, y, " + many, "return function () { return x + y + p99; }")({x: 1}, 2, ...Array.from({length: 100}, (_, i) => i))(), 102);
assertEq(new Function(many + ", q", "var q; function p5() { return 'fun'; } return function () { return p5() + q; }")(...Array.from({length: 100}, (_, i) => i), 3)(), "fun3");

// let, const and class in a block of many; the same name further in; assignment to a const still throws
var lets = ""; for (var i = 0; i < 200; i++) lets += "let l" + i + " = " + i + "; const c" + i + " = " + i + ";";
var g = new Function("var l5 = 'outer', only = 'o'; { " + lets + " class K { static k() { return l199 + c3; } } return [() => l5 + only, () => { l7 = 70; return l7; }, () => { c7 = 1; }, () => { let l8 = 'in'; return (() => l8)(); }, K, () => typeof nowhere, () => { return later; }]; let later; }")();
assertEq(g[0](), "5o"); assertEq(g[1](), 70);
var threw = false; try { g[2](); } catch (e) { threw = e instanceof TypeError; } assertEq(threw, true);
assertEq(g[3](), "in"); assertEq(g[4].k(), 202); assertEq(g[5](), "undefined");
threw = false; try { g[6](); } catch (e) { threw = e instanceof ReferenceError; } assertEq(threw, true);

// two large scopes, one in the other, six in turn, eval that adds to one, and arguments
var six = [];
for (var j = 0; j < 6; j++) six.push(new Function(big(100, "var me = " + j + ";", "return function (n) { " + big(100, "", "return function () { return me * 1000 + v99 + v0 + n; };") + " }"))());
for (var k = 0; k < 2; k++) six.forEach((f, j) => assertEq(f(5)(), j * 1000 + 104));
assertEq(new Function(big(100, "", "eval('var added = 9'); return function () { return added + v3; }"))()(), 12);
assertEq(new Function(big(100, "", "return () => arguments[0] + v3;"))(4)(), 7);
