# Vivado 2023.1 Tcl Console, with the Aragatz design_1 open.
# Load add_hvps_sources.tcl first unless build_from_git.tcl already did so.
# Only edit the current BD in memory. Leave saving and pin constraints to the user.

namespace eval ::aragatz_hvps::bd {
    # Module Reference, GP0 interconnect output, base, LVDS pair names.
    variable devices {
        axi_cathode_ctrl_bd M02 0x43C00000 {GTU_HV CLK_HV DATA_HV}
        hv_hk_bd            M03 0x43C20000 {sck mosi cs_exp cs_dac miso intr}
    }
    variable bus ps7_0_axi_periph
    variable ps processing_system7_0
    variable reset proc_sys_reset_0/peripheral_aresetn
    variable window 0x00010000

    proc one {objects label} {
        if {[llength $objects] != 1} {
            error "Expected one $label, found [llength $objects]"
        }
        return [lindex $objects 0]
    }

    proc pin {name} {
        return [one [get_bd_pins -quiet $name] "pin $name"]
    }

    proc interface {name} {
        return [one [get_bd_intf_pins -quiet $name] "interface $name"]
    }

    proc connected_net {name} {
        return [one [get_bd_nets -quiet -of_objects [pin $name]] "net on $name"]
    }

    proc free_pin {name} {
        if {[llength [get_bd_nets -quiet -of_objects [pin $name]]]} {
            error "$name already connected. Existing wiring was left intact."
        }
    }

    proc free_interface {name} {
        if {[llength [get_bd_intf_nets -quiet -of_objects [interface $name]]]} {
            error "$name already connected. Existing wiring was left intact."
        }
    }

    # Address Editor properties can be displayed as e.g. 64K or 0x0001_0000.
    proc bytes {value} {
        set n [string map {_ {}} [string trim $value]]
        if {[regexp -nocase {^([0-9]+)([KMG])B?$} $n -> count unit]} {
            set shift [dict get {K 10 M 20 G 30} [string toupper $unit]]
            return [expr {wide($count) << $shift}]
        }
        if {![string is wideinteger -strict $n]} { error "Unexpected address or range '$value'" }
        return [expr {wide($n)}]
    }

    # Before editing, each window must be vacant. After validation, read back
    # the PS master segments rather than relying on an assignment's return code.
    proc check_addresses {space stage} {
        variable devices
        variable window
        set found {}
        foreach seg [get_bd_addr_segs -of_objects $space] {
            set lo [bytes [get_property OFFSET $seg]]
            set size [bytes [get_property RANGE $seg]]
            foreach {module mi base pairs} $devices {
                if {$lo >= $base + $window || $base >= $lo + $size} { continue }
                if {$stage eq "before" || $lo != $base || $size != $window} {
                    error "Address conflict with $seg in $space (wanted $base for $module)"
                }
                lappend found $module
            }
        }
        if {$stage eq "after"} {
            foreach {module mi base pairs} $devices {
                if {$module ni $found} {
                    error "Missing 64 KiB window at $base in $space for $module"
                }
                puts "HVPS: ${module}_0 on ${mi}_AXI at $base (64 KiB)"
            }
        }
    }

    # Check all known conflicts before adding cells or changing NUM_MI.
    proc preflight {} {
        variable bus
        variable ps
        variable reset
        variable devices
        set zynq [one [get_bd_cells -quiet $ps] $ps]
        set fabric [one [get_bd_cells -quiet $bus] $bus]
        set count [get_property CONFIG.NUM_MI $fabric]
        if {![string is integer -strict $count] || $count < 2} {
            error "Unexpected $bus CONFIG.NUM_MI '$count'"
        }
        if {[get_property CONFIG.PCW_CLK0_FREQ $zynq] != 200000000} {
            error "Expected FCLK_CLK0 at 200 MHz. Check the Aragatz PS preset."
        }
        set clk [connected_net $ps/FCLK_CLK0]
        set rst [connected_net $reset]
        if {![llength [get_bd_pins -quiet $ps/IRQ_F2P]]} {
            error "Missing $ps/IRQ_F2P. Check fabric interrupts in the Aragatz PS preset."
        }
        free_pin $ps/IRQ_F2P
        foreach {a b} [list $ps/M_AXI_GP0 $bus/S00_AXI \
                           $bus/M00_AXI camera_capture_bd_0/S_AXI \
                           $bus/M01_AXI camera_test_gen_bd_0/S_AXI] {
            set link [one [get_bd_intf_nets -quiet -of_objects [interface $a]] "net on $a"]
            if {[get_bd_intf_nets -quiet -of_objects [interface $b]] ne $link} {
                error "Expected $a connected to $b"
            }
        }
        foreach mi {M00 M01} {
            if {[connected_net $bus/${mi}_ACLK] ne $clk ||
                [connected_net $bus/${mi}_ARESETN] ne $rst} {
                error "Unexpected clock or reset on $bus/$mi"
            }
        }
        set space [one [get_bd_addr_spaces -quiet $ps/Data] "$ps/Data address space"]
        check_addresses $space before

        foreach {module mi base pairs} $devices {
            set cell ${module}_0
            if {![can_resolve_reference $module]} {
                error "Missing $module. Run source scripts/add_hvps_sources.tcl first."
            }
            # Also accept bare instances placed manually with Add Module.
            set existing [get_bd_cells -quiet $cell]
            if {[llength $existing]} {
                if {![string match "*:module_ref:${module}:*" [get_property VLNV $existing]]} {
                    error "Cell name $cell is already in use"
                }
                free_interface $cell/S_AXI
                free_pin $cell/clk
                free_pin $cell/aresetn
                if {$module eq "hv_hk_bd"} { free_pin $cell/intr_out }
            }
            if {[llength [get_bd_intf_pins -quiet $bus/${mi}_AXI]]} {
                free_interface $bus/${mi}_AXI
                free_pin $bus/${mi}_ACLK
                free_pin $bus/${mi}_ARESETN
            }
            foreach pair $pairs {
                foreach side {p n} {
                    set signal ${pair}_$side
                    if {[llength [get_bd_ports -quiet ${signal}_0]] ||
                        [llength [get_bd_intf_ports -quiet ${signal}_0]]} {
                        error "External port ${signal}_0 already exists"
                    }
                    if {[llength $existing]} { free_pin $cell/$signal }
                }
            }
        }
    }

    proc connect_devices {} {
        variable bus
        variable ps
        variable reset
        variable devices
        variable window
        set fabric [get_bd_cells $bus]
        if {[get_property CONFIG.NUM_MI $fabric] < 4} {
            set_property CONFIG.NUM_MI 4 $fabric
        }
        set clk [get_property NAME [connected_net $ps/FCLK_CLK0]]
        set rst [get_property NAME [connected_net $reset]]
        set space [get_bd_addr_spaces $ps/Data]
        foreach {module mi base pairs} $devices {
            set cell ${module}_0
            if {![llength [get_bd_cells -quiet $cell]]} {
                one [create_bd_cell -type module -reference $module $cell] $cell
            }
            set slave [interface $cell/S_AXI]
            connect_bd_intf_net [interface $bus/${mi}_AXI] $slave
            connect_bd_net -net $clk [pin $bus/${mi}_ACLK] [pin $cell/clk]
            connect_bd_net -net $rst [pin $bus/${mi}_ARESETN] [pin $cell/aresetn]

            # Only map this slave. The segment name may depend on Vivado's inference.
            set reg [one [get_bd_addr_segs -quiet -of_objects $slave] "segment for $slave"]
            assign_bd_address -target_address_space $space -offset $base -range $window $reg

            # Match the external names in hv_cath/system.xdc. Buffers live in VHDL.
            foreach pair $pairs {
                foreach side {p n} {
                    set signal ${pair}_$side
                    set p [pin $cell/$signal]
                    set port [create_bd_port -dir [get_property DIR $p] ${signal}_0]
                    connect_bd_net $p $port
                }
            }
        }
        connect_bd_net [pin hv_hk_bd_0/intr_out] [pin $ps/IRQ_F2P]
    }

    proc run {} {
        variable ps
        if {![llength [get_projects -quiet]] || [current_bd_design -quiet] ne "design_1"} {
            error "Open the Aragatz project and select design_1 in IP Integrator first."
        }
        set previous [current_bd_instance .]
        set grouped 0
        set editing 0
        set failed [catch {
            current_bd_instance /
            preflight
            set grouped [startgroup -try]
            set editing 1
            connect_devices
            if {$grouped} {
                endgroup
                set grouped 0
            }
            validate_bd_design
            check_addresses [one [get_bd_addr_spaces $ps/Data] "$ps/Data"] after
        } message options]
        if {$grouped} { catch {endgroup} }
        current_bd_instance $previous
        if {$failed} {
            if {$editing} {
                puts "HVPS: partial edits may remain in memory. Inspect the BD before saving or retrying."
            }
            return -options $options $message
        }
        puts "HVPS: design_1 validated. Review the diagram, addresses and 18 external ports. BD NOT SAVED."
    }
}
::aragatz_hvps::bd::run
