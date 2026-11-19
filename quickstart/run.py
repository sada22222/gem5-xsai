"""Run the XSAI preset with the operator regression seed."""
import runpy
import sys
from pathlib import Path

from _m5.core import seedRandom

configs = Path(__file__).resolve().parents[1] / 'configs'
entry = configs / 'example' / 'kmhv2_matrix.py'
sys.path[:0] = [str(configs), str(entry.parent)]
sys.argv[0] = str(entry)
seedRandom(1)
runpy.run_path(str(entry), run_name='__m5_main__')
