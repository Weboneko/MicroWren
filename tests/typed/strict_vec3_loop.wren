#!strict
struct Vec3 {
  var x: Float
  var y: Float
  var z: Float
}

var sum: Int = 0
for (i: Int in 0...1000) {
  sum = sum + i
}
System.print(sum) // expect: 499500

var v: Vec3 = Vec3.new(1.5, 2.5, 4.0)
v.x = v.x + 2.0
System.print(v.x + v.y + v.z) // expect: 10
