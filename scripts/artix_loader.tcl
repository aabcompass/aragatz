# Vivado 2023.1. Sourcing this file only defines commands.
# With the existing HVPS version of design_1 open, run one step at a time:
#   artix::check
#   artix::add
#   artix::xdc
# Inspect the result before saving. See docs/artix_loader.md.
namespace eval ::artix {
    variable root [file normalize [file join [file dirname [info script]] ..]]
    variable ps processing_system7_0
    variable bus ps7_0_axi_periph
    variable clk processing_system7_0/FCLK_CLK0
    variable rst proc_sys_reset_0/peripheral_aresetn
    variable window 0x10000
    variable original {
        M00 camera_capture_bd_0/S_AXI   0x40000000
        M01 camera_test_gen_bd_0/S_AXI  0x40010000
        M02 axi_cathode_ctrl_bd_0/S_AXI 0x43C00000
        M03 hv_hk_bd_0/S_AXI            0x43C20000
    }
    variable extra {
        M04 artix_gpio/S_AXI    0x41200000
        M05 artix_spi/AXI_LITE  0x41E00000
    }
    variable ips {
        artix_gpio xilinx.com:ip:axi_gpio:2.0
        artix_spi  xilinx.com:ip:axi_quad_spi:3.2
    }
    # Keep a bidirectional GPIO. Software holds DATA=0 and switches TRI[0].
    variable settings
    set settings(artix_gpio) {
        CONFIG.C_GPIO_WIDTH 1 CONFIG.C_IS_DUAL 0 CONFIG.C_INTERRUPT_PRESENT 0
        CONFIG.C_ALL_INPUTS 0 CONFIG.C_ALL_OUTPUTS 0
        CONFIG.C_DOUT_DEFAULT 0x00000000 CONFIG.C_TRI_DEFAULT 0x00000001
    }
    set settings(artix_spi) {
        CONFIG.C_XIP_MODE 0 CONFIG.C_TYPE_OF_AXI4_INTERFACE 0
        CONFIG.C_SPI_MODE 0 CONFIG.C_NUM_TRANSFER_BITS 8 CONFIG.C_NUM_SS_BITS 1
        CONFIG.C_SCK_RATIO 16 CONFIG.C_FIFO_DEPTH 16 CONFIG.C_USE_STARTUP 0
    }
    variable outputs {sck_o artix_cclk io0_o artix_din}
    variable gpio_port artix_program_b

    proc one {objects label} {
        if {[llength $objects] != 1} { error "Expected one $label, found [llength $objects]" }
        return [lindex $objects 0]
    }

    proc cell {name} { return [one [get_bd_cells -quiet $name] $name] }
    proc pin {name} { return [one [get_bd_pins -quiet $name] $name] }
    proc intf {name} { return [one [get_bd_intf_pins -quiet $name] $name] }
    proc net {obj} { return [one [get_bd_nets -quiet -of_objects $obj] "net on $obj"] }
    proc link {obj} { return [one [get_bd_intf_nets -quiet -of_objects $obj] "net on $obj"] }

    proc wire_check {source target} {
        if {[net [pin $source]] ne [net [pin $target]]} {
            error "Expected $source connected to $target"
        }
    }

    proc bus_check {source target} {
        if {[link [intf $source]] ne [link [intf $target]]} {
            error "Expected $source connected to $target"
        }
    }

    proc number {value} {
        set n [string map {_ {}} [string trim $value]]
        if {[regexp -nocase {^([0-9]+)([KMG])(i?B)?$} $n -> count unit]} {
            return [expr {wide($count) << [dict get {K 10 M 20 G 30} [string toupper $unit]]}]
        }
        if {[string is wideinteger -strict $n]} { return [expr {wide($n)}] }
        if {[string is boolean -strict $n]} { return [expr {!!$n}] }
        error "Unexpected numeric value '$value'"
    }

    proc expect {obj key want} {
        set got [get_property $key $obj]
        if {[number $got] != [number $want]} { error "$obj $key is '$got', expected $want" }
    }

    # Check the PS master windows AND the slave behind each window.
    proc addresses {installed} {
        variable ps
        variable original
        variable extra
        variable window
        set space [one [get_bd_addr_spaces -quiet $ps/Data] "$ps/Data"]
        set mapped [get_bd_addr_segs -of_objects $space]
        foreach {mi name base} [concat $original $extra] {
            set vacant [expr {!$installed && $mi in {M04 M05}}]
            set seen 0
            foreach seg $mapped {
                set lo [number [get_property OFFSET $seg]]
                set size [number [get_property RANGE $seg]]
                if {$lo >= $base + $window || $lo + $size <= $base} { continue }
                if {$vacant || $seen || $lo != $base || $size != $window} {
                    error "Address conflict with $seg at $base for $name"
                }
                set slave [one [get_bd_addr_segs -of_objects [intf $name]] "segment of $name"]
                if {$slave ni [get_bd_addr_segs -of_objects $seg]} {
                    error "$seg at $base does not address $name"
                }
                set seen 1
            }
            if {!$vacant && !$seen} { error "Missing address $base for $name" }
            puts [format "  %s  %-30s  %s  64 KiB  %s" $mi $name $base [expr {$vacant ? "free" : "mapped"}]]
        }
    }

    proc context {project_dir} {
        variable root
        if {![llength [get_projects -quiet]] || [current_bd_design -quiet] ne "design_1"} {
            error "Open the Aragatz project and select design_1 first"
        }
        set proj [current_project]
        set dir [file normalize [get_property DIRECTORY $proj]]
        puts "Artix project: $dir ($proj), sources: $root"
        if {$project_dir eq ""} {
            if {$dir ne $root && [string first "$root/" "$dir/"] != 0} {
                error "Project directory is outside $root"
            }
        } elseif {$dir ne [file normalize $project_dir]} {
            error "Expected project directory $project_dir"
        }
        if {![string equal -nocase [get_property PART $proj] xc7z035ffg676-2]} {
            error "Expected Zynq xc7z035ffg676-2"
        }
        if {![string match "2023.1*" [version -short]]} { error "Expected Vivado 2023.1" }
    }

    proc inspect {installed} {
        variable ps
        variable bus
        variable clk
        variable rst
        variable original
        variable extra
        variable ips
        variable outputs
        variable gpio_port
        expect [cell $ps] CONFIG.PCW_CLK0_FREQ 200000000
        expect [cell $bus] CONFIG.NUM_MI [expr {$installed ? 6 : 4}]
        bus_check $ps/M_AXI_GP0 $bus/S00_AXI
        bus_check camera_capture_bd_0/M_AXI $ps/S_AXI_HP0
        wire_check hv_hk_bd_0/intr_out $ps/IRQ_F2P
        foreach {id val} {0 1 1 0} {
            set c xlconstant_$id
            expect [cell $c] CONFIG.CONST_VAL $val
            expect [cell $c] CONFIG.CONST_WIDTH 1
            net [pin $c/dout]
        }
        set devices $original
        if {$installed} { set devices [concat $devices $extra] }
        foreach {mi name base} $devices {
            bus_check $bus/${mi}_AXI $name
            wire_check $clk $bus/${mi}_ACLK
            wire_check $rst $bus/${mi}_ARESETN
        }
        addresses $installed
        if {!$installed} {
            foreach {name ip} $ips {
                one [get_ipdefs -all $ip] $ip
                if {[llength [get_bd_cells -quiet $name]]} { error "Cell $name exists" }
            }
            foreach name [list $gpio_port artix_cclk artix_din] {
                if {[llength [get_bd_ports -quiet $name]] || [llength [get_bd_intf_ports -quiet $name]]} {
                    error "Port $name exists"
                }
            }
            return
        }
        foreach {name ip} $ips {
            set c [cell $name]
            if {[get_property VLNV $c] ne $ip} { error "Expected $ip at $name" }
            foreach {key val} [options $name] { expect $c $key $val }
            wire_check $clk $name/s_axi_aclk
            wire_check $rst $name/s_axi_aresetn
        }
        wire_check $clk artix_spi/ext_spi_clk
        foreach {source target} [ties] { wire_check $source $target }
        foreach {sig name} $outputs {
            set port [one [get_bd_ports -quiet $name] $name]
            if {[get_property DIR $port] ne "O" || [net $port] ne [net [pin artix_spi/$sig]]} {
                error "Invalid output $name"
            }
        }
        set port [one [get_bd_intf_ports -quiet $gpio_port] $gpio_port]
        if {[link $port] ne [link [intf artix_gpio/GPIO]]} { error "Check $gpio_port interface" }
    }

    proc options {name} {
        variable settings
        set cfg $settings($name)
        if {$name eq "artix_spi"} {
            # GUI-only properties differ across revisions of v3.2.
            set keys [list_property [cell $name]]
            foreach {key val} {C_USE_STARTUP_INT 0 Master_mode 1 FIFO_INCLUDED 1 Async_Clk 0} {
                set idx [lsearch -nocase -exact $keys CONFIG.$key]
                if {$idx >= 0} { lappend cfg [lindex $keys $idx] $val }
            }
        }
        return $cfg
    }

    proc ties {} {
        # Standard SPI master, no physical slave select or MISO on the board.
        set result {}
        foreach {sig id} {spisel 0 ss_i 0 io1_i 1 io0_i 1 sck_i 1} {
            if {[llength [get_bd_pins -quiet artix_spi/$sig]]} {
                lappend result xlconstant_$id/dout artix_spi/$sig
            }
        }
        return $result
    }

    proc extend {source args} {
        connect_bd_net -net [get_property NAME [net [pin $source]]] {*}$args
    }

    proc install {} {
        variable bus
        variable ps
        variable clk
        variable rst
        variable extra
        variable ips
        variable outputs
        variable gpio_port
        variable window
        foreach {name ip} $ips {
            set c [one [create_bd_cell -type ip -vlnv $ip $name] $name]
            set_property -dict [options $name] $c
        }
        set_property CONFIG.NUM_MI 6 [cell $bus]
        foreach {mi name base} $extra {
            set c [lindex [split $name /] 0]
            set slave [intf $name]
            connect_bd_intf_net [intf $bus/${mi}_AXI] $slave
            extend $clk [pin $bus/${mi}_ACLK] [pin $c/s_axi_aclk]
            extend $rst [pin $bus/${mi}_ARESETN] [pin $c/s_axi_aresetn]
            set reg [one [get_bd_addr_segs -of_objects $slave] "segment for $name"]
            assign_bd_address -target_address_space [get_bd_addr_spaces $ps/Data] \
                -offset $base -range $window $reg
        }
        extend $clk [pin artix_spi/ext_spi_clk]
        foreach {source target} [ties] { extend $source [pin $target] }
        foreach {sig name} $outputs {
            connect_bd_net [pin artix_spi/$sig] [create_bd_port -dir O $name]
        }
        set port [create_bd_intf_port -mode Master -vlnv xilinx.com:interface:gpio_rtl:1.0 $gpio_port]
        connect_bd_intf_net [intf artix_gpio/GPIO] $port
    }

    proc constraints {add} {
        variable root
        set path [file join $root constraints artix_loader.xdc]
        if {![file isfile $path]} { error "Missing $path" }
        set fs [one [get_filesets -quiet constrs_1] constrs_1]
        set xdc {}
        foreach f [get_files -quiet -of_objects $fs] {
            set filename [file normalize [get_property NAME $f]]
            if {[file tail $filename] ne [file tail $path]} { continue }
            if {$filename ne $path} { error "Conflicting loader constraints: $filename" }
            if {![get_property IS_ENABLED $f]} { error "Disabled $path" }
            set xdc $f
        }
        if {!$add} { return }
        if {$xdc eq ""} {
            add_files -norecurse -fileset constrs_1 [list $path]
            set xdc [one [get_files -quiet [list $path]] $path]
        }
        set_property USED_IN_SYNTHESIS false $xdc
        set_property USED_IN_IMPLEMENTATION true $xdc
        puts "ARTIX XDC OK: $path (implementation only)"
    }

    proc run {action project_dir} {
        context $project_dir
        set prev [current_bd_instance .]
        set grouped 0
        set editing 0
        set failed [catch {
            current_bd_instance /
            constraints 0
            if {$action in {check add}} {
                inspect 0
                puts "ARTIX CHECK OK: FCLK0 200 MHz, M04/M05 available, IRQ_F2P from HVPS"
            }
            if {$action eq "add"} {
                set grouped [startgroup -try]
                set editing 1
                install
                if {$grouped} {
                    endgroup
                    set grouped 0
                }
            }
            if {$action ne "check"} {
                validate_bd_design
                inspect 1
                puts "ARTIX BD OK: PROGRAM_B, CCLK 12.5 MHz, DIN. BD NOT SAVED by this script."
                if {$action eq "xdc"} { constraints 1 }
            }
        } message options]
        if {$grouped} { catch {endgroup} }
        current_bd_instance $prev
        if {$failed} {
            if {$editing} { puts "Artix: partial edits may remain. Do not save or rerun over partial edits." }
            return -options $options $message
        }
    }

    proc check {}  { run check "" }
    proc add {}    { run add "" }
    proc verify {} { run verify "" }
    proc xdc {}    { run xdc "" }

    # Run after opening the implemented design. The wrapper owns the GPIO IOBUF.
    proc io {} {
        foreach {pattern dir ball} {
            ^artix_din$ OUT V18
            ^artix_cclk$ OUT V19
            {^artix_program_b_tri_io(\[0\])?$} INOUT AE18
        } {
            set p [one [get_ports -quiet -regexp $pattern] "implemented port $pattern"]
            foreach {key want} [list DIRECTION $dir PACKAGE_PIN $ball IOSTANDARD LVCMOS33] {
                set got [get_property $key $p]
                if {$got ne $want} { error "$p $key is '$got', expected $want" }
            }
            puts "  $p $dir $ball LVCMOS33"
        }
        puts "ARTIX IO OK: check board voltages separately"
    }
}
