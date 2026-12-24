# Aragatz HVPS I/O for xc7z035ffg676-2. Apply during implementation.
# Source: aabcompass/zynq_board @ 69e285ead136b5f7291b848f3621b2145060ad88
# clkFromArt.srcs/constrs_1/new/system.xdc
# The VHDL instantiates IBUFDS/OBUFDS. Keep the legacy P-pin assignments
# and specify the I/O standard on both legs of each differential pair.

# Cathode outputs
set_property PACKAGE_PIN AB11 [get_ports GTU_HV_p_0]
set_property IOSTANDARD LVDS_25 [get_ports GTU_HV_p_0]
set_property IOSTANDARD LVDS_25 [get_ports GTU_HV_n_0]
set_property PACKAGE_PIN AA13 [get_ports CLK_HV_p_0]
set_property IOSTANDARD LVDS_25 [get_ports CLK_HV_p_0]
set_property IOSTANDARD LVDS_25 [get_ports CLK_HV_n_0]
set_property PACKAGE_PIN AB12 [get_ports DATA_HV_p_0]
set_property IOSTANDARD LVDS_25 [get_ports DATA_HV_p_0]
set_property IOSTANDARD LVDS_25 [get_ports DATA_HV_n_0]

# HV housekeeping outputs
set_property PACKAGE_PIN Y12 [get_ports sck_p_0]
set_property IOSTANDARD LVDS_25 [get_ports sck_p_0]
set_property IOSTANDARD LVDS_25 [get_ports sck_n_0]
set_property PACKAGE_PIN Y10 [get_ports mosi_p_0]
set_property IOSTANDARD LVDS_25 [get_ports mosi_p_0]
set_property IOSTANDARD LVDS_25 [get_ports mosi_n_0]
set_property PACKAGE_PIN AE10 [get_ports cs_exp_p_0]
set_property IOSTANDARD LVDS_25 [get_ports cs_exp_p_0]
set_property IOSTANDARD LVDS_25 [get_ports cs_exp_n_0]
set_property PACKAGE_PIN W13 [get_ports cs_dac_p_0]
set_property IOSTANDARD LVDS_25 [get_ports cs_dac_p_0]
set_property IOSTANDARD LVDS_25 [get_ports cs_dac_n_0]

# HV housekeeping inputs
set_property PACKAGE_PIN AA15 [get_ports miso_p_0]
set_property IOSTANDARD LVDS_25 [get_ports miso_p_0]
set_property IOSTANDARD LVDS_25 [get_ports miso_n_0]
set_property PACKAGE_PIN AC14 [get_ports intr_p_0]
set_property IOSTANDARD LVDS_25 [get_ports intr_p_0]
set_property IOSTANDARD LVDS_25 [get_ports intr_n_0]
