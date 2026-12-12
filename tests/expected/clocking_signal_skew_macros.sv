interface i (input logic clk);
  clocking cb @(posedge clk);
    input `SKEW a, b;
    output `SKEW c;
    input `SKEW output `SKEW d;
  endclocking
endinterface
