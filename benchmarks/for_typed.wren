#!strict
// MicroWren #!strict unboxed Int loop (1,000,000 iterations -> FOR_I32_INC + ADD_I32)
var start: Float = System.clock
var sum: Int = 0
for (i: Int in 0...1000000) {
  sum = sum + i
}
var elapsed: Float = System.clock - start
System.print(sum)
System.print("elapsed: %(elapsed)")
