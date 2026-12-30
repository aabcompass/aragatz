#!/usr/bin/env python3
"""Original EC7-only check with DAC 2500 on EC7 and zero on every other EC."""

import sys

from check_hvps import main


if __name__ == "__main__":
    sys.exit(main(fixed_ec=(7,), dac=(0, 0, 0, 0, 0, 0, 2500, 0, 0)))
