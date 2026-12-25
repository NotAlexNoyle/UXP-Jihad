
// Out of bounds writes on typed arrays are uneffectful for all integers.

var x = new Int32Array(10);

function f() {
    for (var i = -100; i < 100; i++) {
	x[i] = i + 1;
	if (i >= 0 && i < 10)
	    assertEq(x[i], i + 1);
	else
	    assertEq(x[i], undefined);
    }
}
f();

// Really big integers not representable with a double or uint64 are still integers.

var bigint = "" + Math.pow(2, 53);
x[bigint] = "twelve";
assertEq(x[bigint], undefined);

// As a string these digits are no number's own way of writing it: 1e+22 is.
x["9999999999999999999999"] = "twelve";
assertEq(x["9999999999999999999999"], "twelve");
x[9999999999999999999999] = "twelve";
assertEq(x[9999999999999999999999], undefined);

// Every number as Number::toString writes it is an index of a typed array (ES2017 9.4.5).

for (var name of ["Infinity", "-Infinity", "NaN", "1.5", "-0", "1e+22"]) {
    x[name] = "twelve";
    assertEq(x[name], undefined);
    assertEq(name in x, false);
}
