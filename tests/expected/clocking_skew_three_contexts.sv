interface i (input logic clk);
  clocking cb @(posedge clk);
    default input `S;
    input  /* sample */ `S(3) a;
    output `S(4) b;
  endclocking
  localparam int k = `S;
endinterface
