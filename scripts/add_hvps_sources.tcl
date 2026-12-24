# Load the sources in an open project. Run add_hvps_bd.tcl separately to edit the BD.
if {![llength [get_projects -quiet]]} {
    error "Open the Aragatz Vivado project before adding HVPS sources"
}
namespace eval ::aragatz_hvps {
    set dir [file normalize [file join [file dirname [info script]] .. ip_repo hvps_ctrl]]
    set reader [file join $dir scripts read_legacy.tcl]
    if {![file isfile $reader]} {
        error "Missing $reader. Run git submodule update --init -- ip_repo/hvps_ctrl"
    }

    set adapters {}
    foreach name {axi_cathode_ctrl_bd hv_hk_bd} {
        set path [file join $dir rtl $name.v]
        if {![file isfile $path]} { error "Missing HVPS adapter: $path" }
        lappend adapters $path
    }

    source $reader
    add_files -norecurse -fileset sources_1 $adapters
    update_compile_order -fileset sources_1
    foreach path $adapters {
        set name [file rootname [file tail $path]]
        if {![can_resolve_reference $name]} {
            error "Cannot resolve HVPS Module Reference: $name"
        }
    }
    puts "HVPS Module References available: axi_cathode_ctrl_bd, hv_hk_bd"
}
