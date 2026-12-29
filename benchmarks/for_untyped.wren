// Classic Wren 0.4 untyped for-loop sum benchmark (1,000,000 iterations)
var start = System.clock
var sum = 0
for (i in 0...1000000) {
  sum = sum + i
}
var elapsed = System.clock - start
System.print(sum)
System.print("elapsed: %(elapsed)")
