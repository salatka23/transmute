"""Generate SDK-free translation units without changing the shared FX sources."""
from pathlib import Path
import re
import sys

source, output = map(Path, sys.argv[1:])


def clean(path):
    return re.sub(r'^#include\s+<[^>]+>', '', path.read_text(), flags=re.MULTILINE)


body = clean(source)
if '#include "fxcorpus_dll.h"' in body:
    header = clean(source.with_name("fxcorpus_dll.h")).replace("#pragma once", "")
    body = body.replace('#include "fxcorpus_dll.h"', header)
prefix = '#include "compat.h"\n'
if source.stem == "fxcorpus_dll":
    prefix += '#include "dll_start.h"\n'
if source.stem == "seh":
    prefix += '#include "exceptions.h"\n'
if source.stem == "win32_callbacks":
    prefix += '#include "callback_api.h"\n'
if source.suffix == ".cpp":
    sys.dont_write_bytecode = True
    import adapt
    prefix += '#include "thread_api.h"\n'
    body = adapt.replace(body, "int main() {", 'extern "C" int main() {')
    if source.stem == "tls":
        prefix += '#include "tls_start.h"\n'
        body = adapt.tls(body)
    elif source.stem == "threads":
        body = adapt.threads(body)
output.write_text(prefix + f'#line 1 "{source.name}"\n' + body)
