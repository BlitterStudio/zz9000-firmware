# Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later

open_project ZZ9000_proto/ZZ9000_proto.xpr

set script_dir [file dirname [file normalize [info script]]]

set njobs 4
if { [info exists ::env(NUMBER_OF_PROCESSORS)] } {
    set njobs $::env(NUMBER_OF_PROCESSORS)
} elseif { ![catch {exec nproc} detected_jobs] } {
    set njobs $detected_jobs
}
puts "Using $njobs parallel jobs"

reset_run synth_1
generate_target all [get_files zz9000_ps.bd]
create_ip_run [get_files zz9000_ps.bd]
set formatter_runs [get_runs -quiet -filter {NAME =~ *video_formatter_0_0_synth*}]
if {[llength $formatter_runs] != 1} {
    error "Expected exactly one video_formatter OOC run, found [llength $formatter_runs]"
}
set formatter_run [lindex $formatter_runs 0]
set_property STEPS.SYNTH_DESIGN.TCL.PRE \
    [file join $script_dir apply_formatter_ooc_timing.tcl] $formatter_run
set_property STEPS.SYNTH_DESIGN.TCL.POST \
    [file join $script_dir report_formatter_ooc_timing.tcl] $formatter_run
reset_run $formatter_run
launch_runs $formatter_run -jobs $njobs
wait_on_run $formatter_run
set formatter_status [get_property STATUS $formatter_run]
puts "Formatter OOC synthesis: $formatter_status"
if { [string match "*ERROR*" $formatter_status] || [string match "*FAILED*" $formatter_status] } {
    puts "ERROR: Formatter OOC synthesis failed!"
    exit 1
}

source [file join $script_dir verify_formatter_ooc_timing.tcl]

launch_runs synth_1 -jobs $njobs
wait_on_run synth_1
set synth_status [get_property STATUS [get_runs synth_1]]
puts "Synthesis: $synth_status"
if { [string match "*ERROR*" $synth_status] || [string match "*FAILED*" $synth_status] } {
    puts "ERROR: Synthesis failed!"
    exit 1
}

open_run synth_1
source [file join $script_dir verify_i2s_tx_wiring.tcl]
close_design

# Placement uses Vivado's default directive, as on master. ExtraTimingOpt
# raised C28 overall/i2s WNS to +0.084/+0.179 ns but left the 150 MHz pixel
# domain at +0.084 setup / +0.008 hold, and that image flickered on the A4000
# at 1080p and in PAL HighRes Laced capture. The default-placement C28 image
# (pixel +0.202/+0.044, i2s +0.024) was clean on the same machine with AHI
# playback working. Qualification builds may override this to compare a
# placement strategy without changing RTL.
set placement_directive Default
if {[info exists ::env(ZZ9000_PLACE_DIRECTIVE)] && $::env(ZZ9000_PLACE_DIRECTIVE) ne {}} {
    set placement_directive $::env(ZZ9000_PLACE_DIRECTIVE)
}
puts "Implementation placement directive: $placement_directive"
set_property STEPS.PLACE_DESIGN.ARGS.DIRECTIVE $placement_directive [get_runs impl_1]

if {[info exists ::env(ZZ9000_ROUTE_DIRECTIVE)] && $::env(ZZ9000_ROUTE_DIRECTIVE) ne {}} {
    puts "Implementation routing directive: $::env(ZZ9000_ROUTE_DIRECTIVE)"
    set_property STEPS.ROUTE_DESIGN.ARGS.DIRECTIVE $::env(ZZ9000_ROUTE_DIRECTIVE) [get_runs impl_1]
}
if {[info exists ::env(ZZ9000_INCREMENTAL_CHECKPOINT)] && $::env(ZZ9000_INCREMENTAL_CHECKPOINT) ne {}} {
    set checkpoint [file normalize $::env(ZZ9000_INCREMENTAL_CHECKPOINT)]
    if {![file isfile $checkpoint]} {
        error "Incremental checkpoint not found: $checkpoint"
    }
    puts "Implementation incremental checkpoint: $checkpoint"
    set_property INCREMENTAL_CHECKPOINT $checkpoint [get_runs impl_1]
}

set_property STEPS.POST_ROUTE_PHYS_OPT_DESIGN.TCL.POST \
    [file join $script_dir post_route_phys_opt_retry.tcl] [get_runs impl_1]
launch_runs impl_1 -to_step {phys_opt_design (Post-Route)} -jobs $njobs
wait_on_run impl_1
set impl_status [get_property STATUS [get_runs impl_1]]
puts "Implementation: $impl_status"
if { [string match "*ERROR*" $impl_status] || [string match "*FAILED*" $impl_status] } {
    puts "ERROR: Implementation failed!"
    exit 1
}

open_run impl_1
if {[info exists ::env(ZZ9000_ALLOW_NONRELEASE_TIMING)] &&
    $::env(ZZ9000_ALLOW_NONRELEASE_TIMING) ne {}} {
    set runtime_pixel_setup_floor_ns 0.000
    set overall_setup_floor_ns 0.000
    set i2s_setup_floor_ns 0.000
    puts "Allowing non-release timing floors; all paths must still close."
}
source [file join $script_dir verify_vcap_iob_placement.tcl]
source [file join $script_dir verify_vcap_cdc_timing.tcl]
source [file join $script_dir verify_runtime_pixel_timing.tcl]
close_design

launch_runs impl_1 -to_step write_bitstream -jobs $njobs
wait_on_run impl_1
set bitstream_status [get_property STATUS [get_runs impl_1]]
puts "Bitstream: $bitstream_status"
if { [string match "*ERROR*" $bitstream_status] || [string match "*FAILED*" $bitstream_status] } {
    puts "ERROR: write_bitstream failed!"
    exit 1
}

close_project
puts "Build complete. Bitstream at: ZZ9000_proto/ZZ9000_proto.runs/impl_1/zz9000_ps_wrapper.bit"
