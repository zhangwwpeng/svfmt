interface i (input logic clk);
  clocking cb @(posedge clk);
    default input `SKEW output `SKEW;
  endclocking
  localparam int k = `SKEW;

  clocking parameterized @(posedge clk);
    default input  /* input skew */
    `T(1, 2)
    output
    `T(3, 4);
  endclocking
  localparam int p = `T(5) + 1;
  localparam int existing = `_;
endinterface
