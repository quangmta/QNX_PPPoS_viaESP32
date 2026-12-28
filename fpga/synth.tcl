# Run out-of-context in a scratch directory. No board pins or AXI base assumed.
set src [file dirname [file normalize [info script]]]
set part xck26-sfvc784-2LV-c
if {[llength $argv]} { set part [lindex $argv 0] }
read_verilog [file join $src spi_ppp_slave.v]
synth_design -mode out_of_context -top spi_ppp_slave -part $part
create_clock -period 10.000 [get_ports s_axi_aclk]
report_utilization -file spi_util.rpt
report_timing_summary -file spi_timing.rpt
write_checkpoint -force spi_ppp_slave.dcp
