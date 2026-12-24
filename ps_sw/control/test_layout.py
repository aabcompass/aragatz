"""Fail closed on mismatched BSPs and unmapped master address ranges."""
import unittest
from xml.etree import ElementTree as ET
from layout import generate, reserve

def fixture(n):
    hw=ET.Element("SYSTEM")
    params="#define XPAR_PS7_DDR_0_S_AXI_BASEADDR 0x100000\n#define XPAR_PS7_DDR_0_S_AXI_HIGHADDR 0x3fffffff\n"
    for i,name in enumerate(["camera_test_gen_bd_0"]+[f"camera_capture_bd_{j}" for j in range(n)]):
        m=ET.SubElement(hw,"MODULE",INSTANCE=name)
        addr=hex(0x40000000+65536*i)
        ET.SubElement(hw,"MEMRANGE",INSTANCE=name,BASEVALUE=addr)
        ET.SubElement(m,"PORT",NAME="timestamp",SIGNAME="generator_timestamp")
        params+=f"#define XPAR_{name.upper()}_BASEADDR {addr}U\n"
        if i:
            ET.SubElement(m,"MEMRANGE",INSTANCE="processing_system7_0",MASTERBUSINTERFACE="M_AXI",
                          SLAVEBUSINTERFACE="S_AXI_HP0",ADDRESSBLOCK="HP0_DDR_LOWOCM",
                          BASEVALUE="0",HIGHVALUE=hex((i+1)*0x10000000-1))
    return hw,params

class LayoutTest(unittest.TestCase):
    def test_hvps_layout(self):
        hw, params = fixture(1)
        self.assertIn("#define AR_HAVE_HVPS 0", generate(hw,params)[0])
        for name, base in (("axi_cathode_ctrl_bd_0", 0x43c00000), ("hv_hk_bd_0", 0x43c20000)):
            ET.SubElement(hw,"MODULE",INSTANCE=name)
            region = ET.SubElement(hw,"MEMRANGE",INSTANCE=name,BASEVALUE=hex(base),
                                   HIGHVALUE=hex(base+65535))
            params += f"#define XPAR_{name.upper()}_BASEADDR {base:#x}U\n"
            params += f"#define XPAR_{name.upper()}_HIGHADDR {base+65535:#x}U\n"
            if name.startswith("axi_"):
                with self.assertRaisesRegex(ValueError, "HVPS"):
                    generate(hw,params)
        self.assertIn("#define AR_HAVE_HVPS 1",generate(hw,params)[0])
        for old, new in (("0x43c00000","0x43c10000"), ("0x43c2ffff","0x43c2007f"),
                         ("HV_HK_BD_0_BASEADDR","OLD_BASEADDR")):
            with self.assertRaisesRegex(ValueError, "HVPS"):
                generate(hw, params.replace(old,new))
        old_hw, old_params = fixture(1)
        for design, bsp in ((old_hw,params), (hw,old_params)):
            with self.assertRaisesRegex(ValueError, "HVPS"):
                generate(design,bsp)
        region.set("BASEVALUE","0x43c30000")
        with self.assertRaisesRegex(ValueError, "HVPS"):
            generate(hw,params.replace("0x43c20000","0x43c30000"))

    def test_layout(self):
        for n in (1,2,3):
            hw,params=fixture(n)
            header,end=generate(hw,params)
            self.assertIn(f"XPAR_CAMERA_CAPTURE_BD_{n-1}_BASEADDR",header)
            self.assertEqual(end,(n+1)*0x10000000)
            ld="MEMORY {\n ps7_ddr_0 : ORIGIN = 0x100000, LENGTH = 0x3ff00000\n}"
            self.assertIn(f"__aragatz_capture_limit = {hex(end)};",reserve(ld,end))
    def test_wrong_range_or_bsp(self):
        hw,params=fixture(3)
        with self.assertRaises(ValueError): generate(hw,params.replace("0x40010000U","0x44440000U"))
        hw.findall("MODULE")[-1].find("MEMRANGE").set("HIGHVALUE","0x1fffffff")
        with self.assertRaises(ValueError): generate(hw,params)
    def test_clock_source(self):
        hw,params=fixture(1)
        with self.assertRaises(ValueError): generate(hw,params,1050)
        hw.findall("MODULE")[1].find("PORT").set("SIGNAME","unix_time")
        header,_=generate(hw,params,2625)
        self.assertIn('#define AR_CLOCK "posix"',header)
        self.assertIn("2625U",header)
