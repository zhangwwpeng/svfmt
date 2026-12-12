interface i (input logic clk);
  clocking cb @(posedge clk);
    default input `SKEW output `SKEW;
  endclocking
  clocking other_cb @(posedge clk);
    default input  /* sample */ `INPUT_SKEW output
    `OUTPUT_SKEW(1);
  endclocking

  localparam int width = `WIDTH + 1;
  initial begin
    `uvm_info("CLOCK", "ready", UVM_LOW)
  end
endinterface
