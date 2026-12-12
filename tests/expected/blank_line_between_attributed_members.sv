module top;
  function void setup();
  endfunction

  (* keep *) function void read();
  endfunction

  (* attr, attr2 *) task write();
  endtask

  // Describe the final task.
  (* keep,
     attr2 *)
  task flush();
  endtask

  task finish();
  endtask
endmodule

class methods;
  task start();
  endtask

  (* keep *) virtual function void configure();
  endfunction

  (* keep *)
  (* attr, attr2 *) task run();
  endtask
endclass
