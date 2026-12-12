module m (input logic clk);
  clocking cb @(posedge clk);
    input `SKEW a;
  endclocking
  assign y = `SKEW;
endmodule
