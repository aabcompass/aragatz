# Aragatz: clean project reconstruction from Git.
# Vivado 2023.1, XC7Z035.
# Does not modify the existing Vivado project.

set script_dir [file dirname [file normalize [info script]]]
set root [file normalize [file join $script_dir ..]]
set build_dir [file join $root build aragatz_git_check]

# Optional build location. Never overwrite an earlier Vivado project.
if {[info exists ::env(ARAGATZ_BUILD_DIR)] && $::env(ARAGATZ_BUILD_DIR) ne ""} {
    set build_dir [file normalize $::env(ARAGATZ_BUILD_DIR)]
}

# Safety: never overwrite an existing project.
if {[llength [get_projects -quiet]] != 0} {
    error "Close the current Vivado project first"
}

if {[file exists $build_dir]} {
    error "Build directory already exists: $build_dir"
}

# Collect source files directly from the Git submodules.
set rtl_sources {}

foreach ip {camera_capture camera_test_gen} {
    set rtl_dir [file join $root ip_repo $ip rtl]

    if {![file isdirectory $rtl_dir]} {
        error "Missing submodule directory: $rtl_dir"
    }

    foreach f [glob -nocomplain -directory $rtl_dir *.sv *.v] {
        lappend rtl_sources $f
    }
}

# Module Reference adapters are mandatory.
foreach {ip adapter} {
    camera_capture camera_capture_bd.v
    camera_test_gen camera_test_gen_bd.v
} {
    set f [file join $root ip_repo $ip rtl $adapter]

    if {![file isfile $f]} {
        error "Missing Module Reference adapter: $f"
    }
}

# Create an independent project.
file mkdir [file dirname $build_dir]

create_project aragatz $build_dir \
    -part xc7z035ffg676-2

# Reference sources in place. Do NOT import/copy them.
add_files -norecurse -fileset sources_1 $rtl_sources

# Optional project-level constraints.
# Do not import the standalone-IP clock.xdc files.
set xdc_dir [file join $root constraints]

if {[file isdirectory $xdc_dir]} {
    foreach f [glob -nocomplain -directory $xdc_dir *.xdc] {
        # Both sets of board constraints are attached after their BD checks.
        if {[file tail $f] in {hvps.xdc artix_loader.xdc}} { continue }
        add_files -norecurse -fileset constrs_1 $f
    }
}

# Add the HVPS sources and update compile order before resolving BD modules.
source [file join $script_dir add_hvps_sources.tcl]

# Reconstruct the existing Block Design.
source [file join $script_dir create_bd.tcl]

set bd [get_files -quiet design_1.bd]

if {[llength $bd] != 1} {
    error "Block Design design_1.bd was not created"
}

open_bd_design $bd

# Apply the known-good Zynq-7000 PS preset (DDR, MIO, peripheral clocks).
# The preset defines procs; 'source' alone does NOT apply its settings.
set preset_file [file join $script_dir zynq_ps_config.tcl]
if {![file isfile $preset_file]} {
    error "Missing required PS7 preset: $preset_file"
}
namespace eval ::aragatz_ps7_preset [list source $preset_file]
set ps [get_bd_cells -quiet processing_system7_0]
if {[llength $ps] != 1} {
    error "PS7 cell processing_system7_0 not found"
}
set meta [::aragatz_ps7_preset::getPresetInfo]
if {[dict get $meta vlnv] ne "xilinx.com:ip:processing_system7:5.5"} {
    error "Unexpected PS7 preset VLNV: [dict get $meta vlnv]"
}
if {![::aragatz_ps7_preset::validate_preset $ps]} {
    error "PS7 preset validation failed"
}
set cfg [::aragatz_ps7_preset::apply_preset $ps]
foreach {key value} {
    CONFIG.PCW_CLK0_FREQ 200000000
    CONFIG.PCW_USE_M_AXI_GP0 1
    CONFIG.PCW_USE_S_AXI_HP0 1
} {
    if {![dict exists $cfg $key]} {
        error "Missing required PS7 preset property: $key"
    }
    if {[dict get $cfg $key] ne $value} {
        error "Incompatible PS7 preset value for $key: [dict get $cfg $key]"
    }
}
set_property -dict $cfg $ps
puts "PS7 preset: $preset_file"
puts "PS7 DDR: [get_property CONFIG.PCW_UIPARAM_DDR_PARTNO $ps]"
puts "PS7 DDR high address: [get_property CONFIG.PCW_DDR_RAM_HIGHADDR $ps]"

# Replay the same steps as in the interactive project. Only this clean-build
# entry point saves the resulting design. The preset enables IRQ_F2P.
source [file join $script_dir add_hvps_bd.tcl]
source [file join $script_dir add_hvps_xdc.tcl]
source [file join $script_dir artix_loader.tcl]
::artix::run add $build_dir
::artix::constraints 1
save_bd_design
puts "HVPS + Artix loader: saved design_1 in the new project at $build_dir"

# Generate top-level HDL wrapper.
set wrapper [make_wrapper -files $bd -top]

add_files -norecurse -fileset sources_1 $wrapper

set_property top design_1_wrapper \
    [get_filesets sources_1]

update_compile_order -fileset sources_1

puts "========================================"
puts "Aragatz reconstructed from Git"
puts "Project: $build_dir"
puts "Camera RTL files: [llength $rtl_sources]"
puts "Block Design: design_1 (Capture, Generator, HVPS, Artix loader)"
puts "========================================"
