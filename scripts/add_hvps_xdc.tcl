# Run from Vivado with the HVPS version of design_1 open.
# Reference the repository XDC in the project without editing or saving the BD.
namespace eval ::aragatz_hvps {
    proc add_xdc {path} {
        if {![llength [get_projects -quiet]] || [current_bd_design -quiet] ne "design_1"} {
            error "Open the Aragatz project and the HVPS block design design_1 first."
        }
        set part [get_property PART [current_project]]
        if {![string equal -nocase $part xc7z035ffg676-2]} {
            error "HVPS pin map expects xc7z035ffg676-2, found $part"
        }
        if {![file isfile $path]} { error "Missing HVPS constraints: $path" }
        foreach pair {GTU_HV CLK_HV DATA_HV sck mosi cs_exp cs_dac miso intr} {
            set dir [expr {$pair in {miso intr} ? "I" : "O"}]
            foreach side {p n} {
                set name ${pair}_${side}_0
                set port [get_bd_ports -quiet $name]
                if {[llength $port] != 1 || [get_property DIR $port] ne $dir} {
                    error "Expected design_1 port $name with direction $dir"
                }
            }
        }

        set fs [get_filesets -quiet constrs_1]
        if {[llength $fs] != 1} { error "Missing constraints set constrs_1" }
        set xdc {}
        foreach f [get_files -quiet -of_objects $fs] {
            set filename [get_property NAME $f]
            if {[file tail $filename] ne "hvps.xdc"} { continue }
            if {[file normalize $filename] ne $path} {
                error "Another hvps.xdc is already in constrs_1: $filename"
            }
            set xdc [list $f]
        }
        if {$xdc eq ""} {
            add_files -norecurse -fileset constrs_1 [list $path]
            set xdc [get_files -quiet [list $path]]
        }
        if {[llength $xdc] != 1} { error "Cannot resolve $path in the project" }
        if {![get_property IS_ENABLED $xdc]} { error "HVPS constraints disabled: $path" }
        # Match the use of system.xdc in the original clkFromArt.xpr.
        set_property USED_IN_SYNTHESIS false $xdc
        set_property USED_IN_IMPLEMENTATION true $xdc
        puts "HVPS: 18 BD ports checked. Implementation constraints in constrs_1: $path"
    }
}
::aragatz_hvps::add_xdc [file normalize [file join [file dirname [info script]] .. constraints hvps.xdc]]
