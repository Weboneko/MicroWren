class Guard {
  static check(n: Int) -> Int { return n * 2 }
}
Guard.check("not_a_number") // expect runtime error: TypeError
