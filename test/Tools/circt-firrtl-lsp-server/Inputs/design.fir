FIRRTL version 4.0.0
circuit Top :
  module Child : @[src/Child.scala 3:7]
    input a : UInt<1> @[src/Child.scala 4:15]
    output y : UInt<1> @[src/Child.scala 5:15]

    connect y, a @[src/Child.scala 6:5]

  public module Top : @[src/Top.scala 10:7]
    input clock : Clock @[src/Top.scala 11:15]
    input reset : UInt<1> @[src/Top.scala 11:15]
    input io : { sel : UInt<1>, data : UInt<4>[2], idx : UInt<1>} @[src/Top.scala 12:14]
    output out : UInt<4> @[src/Top.scala 13:15]

    inst c of Child @[src/Top.scala 14:21]
    connect c.a, io.sel @[src/Top.scala 15:9]
    node _T = bits(io.data[0], 0, 0) @[src/Top.scala 16:20]
    node xor = xor(_T, io.sel) @[src/Top.scala 17:18]
    regreset r : UInt<4>, clock, reset, UInt<4>(0h0) @[src/Top.scala 18:20]
    when io.sel : @[src/Top.scala 19:15]
      connect r, io.data[io.idx] @[src/Top.scala 20:7 src/Other.scala 3:4]
    connect out, r @[src/Top.scala 22:10]
    invalidate out @[src/Top.scala 23:10]
