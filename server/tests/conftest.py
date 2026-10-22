# SPDX-License-Identifier: GPL-3.0-or-later
# Every test run gets its own data and config directories (set before the
# package is imported: its paths are read at import time).
import os
import sys
import tempfile

_tmp = tempfile.mkdtemp(prefix='streamand-test-')
os.environ['STREAMAND_DATA'] = os.path.join(_tmp, 'data')
os.environ['STREAMAND_CONFIG'] = os.path.join(_tmp, 'config')
os.environ['XDG_RUNTIME_DIR'] = _tmp
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
