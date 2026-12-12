virtual class methods;
  typedef int count_t;
  function new();
  endfunction : new  // constructor

  // Describe the next method.
  virtual function void configure();
  endfunction

  /* Run the configured operation. */
  task run();
  endtask
  extern function int external_count();
  function int count();
    return 0;
  endfunction
  pure virtual function int abstract_count();
  function void reset();
  endfunction
endclass

interface bus;
  function int read();
    return 1;
  endfunction

  task write();
  endtask


  task flush();
  endtask
endinterface

package utilities;
  function void before_branch();
  endfunction
`ifdef ENABLE_UTILS
  function void enabled();
  endfunction

  function void enabled_second();
  endfunction
`else
  function void disabled();
  endfunction
`endif
  function void after_branch();
  endfunction
endpackage

module top;
  function void setup();
  endfunction

  task run();
  endtask
  assign short_name  = 1'b0;
  assign longer_name = 1'b1;
  if (1) begin : generated
    function void local_setup();
    endfunction
    function void local_reset();
    endfunction
  end
endmodule

program driver;
  task start();
  endtask

  task stop();
  endtask
endprogram

checker monitor;
  function bit first();
    return 1'b0;
  endfunction

  function bit second();
    return 1'b1;
  endfunction
endchecker
