# SPDX-License-Identifier: GPL-3.0-or-later

# impl_1 STEPS.POST_ROUTE_PHYS_OPT_DESIGN.TCL.POST hook.
#
# A second pass can recover a few picoseconds from the first pass's
# placement. Re-run phys_opt_design only while the worst
# per-clock-group setup slack (the same query the release gate uses) is
# below the 0.100 ns release floor, not merely negative: a design whose
# worst group is in [0.000, 0.100) meets every constraint but still gets
# another AggressiveExplore pass (at most 2) so gate-passing builds always
# land at or above the floor.  Designs already at or above the floor are
# left untouched, so they remain bit-for-bit the same as without this hook.

proc zz9000_post_route_worst_setup {} {
    set worst {}
    foreach clock [get_clocks] {
        set paths [get_timing_paths -quiet -from $clock -delay_type max \
            -max_paths 1 -nworst 1]
        if {[llength $paths] == 0} {
            continue
        }
        set slack [get_property SLACK [lindex $paths 0]]
        if {![string is double -strict $slack]} {
            continue
        }
        if {$worst eq {} || $slack < $worst} {
            set worst $slack
        }
    }
    return $worst
}

set zz9000_retry_limit 2
for {set pass 1} {$pass <= $zz9000_retry_limit} {incr pass} {
    set wns [zz9000_post_route_worst_setup]
    if {$wns eq {} || $wns >= 0.100} {
        break
    }
    puts "POST_ROUTE_RETRY: pass $pass, worst group setup slack ${wns}ns; re-running phys_opt_design"
    phys_opt_design -directive AggressiveExplore
}
puts "POST_ROUTE_RETRY: worst group setup slack [zz9000_post_route_worst_setup]ns"
