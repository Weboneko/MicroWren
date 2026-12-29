#!strict
// MicroWren #!strict zero-alloc value struct + FMA float32 kernel (500,000 steps)
struct Vec3 {
  var x: Float
  var y: Float
  var z: Float
}

var start: Float = System.clock
var p: Vec3 = Vec3.new(1.0, 2.0, 3.0)
var v: Vec3 = Vec3.new(0.001, -0.002, 0.003)
var dt: Float = 0.5
for (i: Int in 0...500000) {
  p.x = p.x + v.x * dt
  p.y = p.y + v.y * dt
  p.z = p.z + v.z * dt
}
var elapsed: Float = System.clock - start
System.print(p.x + p.y + p.z)
System.print("elapsed: %(elapsed)")
