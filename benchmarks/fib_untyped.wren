// Classic Wren 0.4 recursive Fibonacci benchmark (fib(28))
class Fib {
  static get(n) {
    if (n < 2) return n
    return Fib.get(n - 1) + Fib.get(n - 2)
  }
}

var start = System.clock
var r = Fib.get(28)
var elapsed = System.clock - start
System.print(r)
System.print("elapsed: %(elapsed)")
