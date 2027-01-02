# PDM-ZYNQ-BOARD, sheets 5/7/9, 33 and 38. Bank 13 on xc7z035ffg676-2.
# Matches zynq_board 69e285e, clkFromArt.srcs/constrs_1/new/system.xdc.
# Check the assembled board levels on DIN and CCLK before programming hardware.
set_property -dict {PACKAGE_PIN V18 IOSTANDARD LVCMOS33} [get_ports artix_din]
set_property -dict {PACKAGE_PIN V19 IOSTANDARD LVCMOS33} [get_ports artix_cclk]

# The 1-bit GPIO interface generates an IOBUF in the HDL wrapper.
# Never drive PROGRAM_B high. Release it to the external pull-up with TRI=1.
set_property -dict {PACKAGE_PIN AE18 IOSTANDARD LVCMOS33} [get_ports -regexp {^artix_program_b_tri_io(\[0\])?$}]
