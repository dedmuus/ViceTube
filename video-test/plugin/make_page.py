# Turns remote_page.html into remote_page.inc (a C++ raw string) for remote_server.cpp.
import os
here = os.path.dirname(os.path.abspath(__file__))
html = open(os.path.join(here, "remote_page.html"), encoding="utf-8").read()
assert ')VT"' not in html
open(os.path.join(here, "remote_page.inc"), "w", encoding="utf-8").write('R"VT(' + html + ')VT"\n')
