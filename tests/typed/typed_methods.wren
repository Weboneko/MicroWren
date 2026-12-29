class FastMath {
  static dot(ax: Float, ay: Float, bx: Float, by: Float) -> Float {
    return ax * bx + ay * by
  }
  static fib(n: Int) -> Int {
    if (n < 2) return n
    var a: Int = 0
    var b: Int = 1
    for (i: Int in 1...n) {
      var t: Int = a + b
      a = b
      b = t
    }
    return b
  }
}

System.print(FastMath.dot(3.0, 4.0, 2.0, 5.0)) // expect: 26
System.print(FastMath.fib(20)) // expect: 6765
