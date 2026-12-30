# Run from a terminal: xsdb scripts/load_capture.tcl ?--cold? ?--control|--control-wdt|--hvps-lab|--hw-tests?
# Default: replace the CPU0 application on an initialized Aragatz board.
# --cold: reset the system and configure PL and PS from the exported platform.
set usage "Usage: xsdb scripts/load_capture.tcl ?--cold? ?--control|--control-wdt|--hvps-lab|--hw-tests?"
if {$argv eq "--help" || $argv eq "-h"} {
    puts $usage
    exit 0
}
foreach opt $argv {
    if {$opt ni {--cold --control --control-wdt --hvps-lab --hw-tests}} {
        puts stderr $usage
        exit 2
    }
}
if {[llength [lsearch -all -inline -not -exact $argv --cold]] > 1} {
    puts stderr $usage
    exit 2
}
set cold [expr {"--cold" in $argv}]
set root [file dirname [file dirname [file normalize [info script]]]]
set elf [file join $root build lwip_capture aragatz_capture.elf]
set banner "Listening on TCP 5001"
if {"--hvps-lab" in $argv} {
    puts "HVPS SPI and manual cathode lab build. Use only with the HV module disconnected."
    set elf [file join $root build hvps_lab aragatz_control.elf]
    set banner "Control TCP 5002, data TCP 5003"
} elseif {"--control-wdt" in $argv} {
    puts "Boot watchdog: send aragatz info within 60 seconds of each ELF start."
    set elf [file join $root build control_wdt aragatz_control.elf]
    set banner "Control TCP 5002, data TCP 5003"
} elseif {"--control" in $argv} {
    set elf [file join $root build control aragatz_control.elf]
    set banner "Control TCP 5002, data TCP 5003"
} elseif {"--hw-tests" in $argv} {
    set elf [file join $root build hw_tests aragatz_hw_tests.elf]
    set banner "ARAGATZ HARDWARE TESTS V3 (press p for the live DDR test)"
}
set url tcp:127.0.0.1:13121

# Validate inputs before interrupting the running application.
set files [list $elf]
if {$cold} {
    set hw [file join $root vitis_workspace design_1_wrapper_1 export design_1_wrapper_1 hw]
    set bit [file join $hw design_1_wrapper.bit]
    set xsa [file join $hw design_1_wrapper.xsa]
    set init [file join $hw ps7_init.tcl]
    lappend files $bit $xsa $init
}
foreach path $files {
    if {![file isfile $path] || ![file readable $path] || [file size $path] == 0} {
        puts stderr "Missing, empty or unreadable file: $path"
        exit 1
    }
}

# -set requires a unique match; target numbers change between JTAG sessions.
proc select_cpu0 {} {
    targets -set -nocase -timeout 8 -filter {name =~ "*Cortex-A9*#0"}
}
proc select_pl {} {
    targets -set -nocase -timeout 8 -filter {name =~ "xc7z035*"}
}

set connected 0
set failed [catch {
    puts "Connecting to $url"
    connect -url $url
    set connected 1
    if {$cold} {
        select_pl
        select_cpu0
        puts "Cold start: resetting the system and programming $bit"
        rst -system -stop
        after 500
        select_pl
        fpga -file $bit
        select_cpu0
        loadhw $xsa
        namespace eval ::xsdb [list source $init]
        ::xsdb::ps7_init
        ::xsdb::ps7_post_config
    } else {
        select_cpu0
        puts "Warm start: resetting Cortex-A9 CPU0"
        rst -processor -stop
    }
    puts "Downloading $elf"
    dow $elf
    con
    puts "CPU0 resumed. Check UART0 (115200 8N1) for: $banner"
} message]
if {$failed} {
    puts stderr "JTAG load failed: $message"
    if {$connected && ![catch {targets} listing]} {
        puts stderr $listing
    }
}
if {$connected} {
    catch {disconnect}
}
exit $failed
