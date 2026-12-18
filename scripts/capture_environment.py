#!/usr/bin/env python3
from __future__ import annotations
import argparse, json, os, pathlib, platform, shutil, subprocess, time

def run(cmd):
    try:
        return subprocess.run(cmd, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False).stdout.strip()
    except Exception as e:
        return f"unavailable: {e}"

p=argparse.ArgumentParser()
p.add_argument('output')
p.add_argument('--command', default='')
a=p.parse_args()
out=pathlib.Path(a.output)
out.parent.mkdir(parents=True, exist_ok=True)
root=pathlib.Path(__file__).resolve().parents[1]
data={
    'captured_at_unix': time.time(),
    'platform': platform.platform(),
    'kernel': run(['uname','-a']),
    'cpu': run(['bash','-lc',"lscpu 2>/dev/null | egrep 'Model name|Socket|Core|Thread|CPU\\(s\\)|Architecture' || true"]),
    'memory': run(['bash','-lc',"free -h 2>/dev/null || true"]),
    'cmake': run(['cmake','--version']).splitlines()[0] if shutil.which('cmake') else 'missing',
    'cxx': run([os.environ.get('CXX','c++'),'--version']).splitlines()[0] if shutil.which(os.environ.get('CXX','c++')) else 'missing',
    'python': platform.python_version(),
    'git_commit': run(['git','-C',str(root),'rev-parse','HEAD']) if (root/'.git').exists() else '',
    'command': a.command,
}
out.write_text(json.dumps(data, indent=2, ensure_ascii=False)+'\n', encoding='utf-8')
print(out)
