module top;
  fixture #(
      .r (a & b & c & d & e & f & g & h & i & j & k & l & m & n & o & p & q & r & s & t),
      .short                                   (1),
      .longer_parameter_name_used_for_alignment(2),
      .ok                                      (3)
  ) u_fixture (
      .much_longer_connection_name (a  & b & c & d & e & f & g & h & i & j & k & l & m & n & o & p & q & r & s & t & u & v & w & x & y & z),  // keep
      .a  (a),
      .bbb(bb),
      .cc (cc)
  );
endmodule
