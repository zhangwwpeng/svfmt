module top;
  fixture u_partial (
      .overlong_connection_name (a & b & f(a, b) & c & d & e & long_signal_name_one & long_signal_name_two & long_signal_name_three),
      .a  (a),
      .bbb(b)
  );
  fixture u_none (
      .overlong_connection_name_one(a & f(
          a, b
      ) & long_signal_name_one & long_signal_name_two & long_signal_name_three),
      .overlong_connection_name_two(b & f(
          c, d
      ) & long_signal_name_one & long_signal_name_two & long_signal_name_three)
  );
endmodule
