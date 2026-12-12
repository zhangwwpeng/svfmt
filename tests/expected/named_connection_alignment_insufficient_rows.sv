module top;
  sub one_fitting_row (
      .p1(f(a, b)),
      .p2 (a + b + c + d + e + f + g + h + i + j + k + l + m + n + o + p + q + r + s + t + u + v + w + x + y + z)
  );

  sub no_fitting_rows (
      .p3 (a & b & c & d & e & f & g & h & i & j & k & l & m & n & o & p & q & r & s & t & u & v & w & x & y & z),
      .p4 (a | b | c | d | e | f | g | h | i | j | k | l | m | n | o | p | q | r | s | t | u | v | w | x | y | z)
  );

  sub both_rows_fit (
      .p  (x),
      .pin(y)
  );
endmodule
