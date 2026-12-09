#!/usr/bin/env python3
# [INPUT]: 已安装的 astra-capture、mock_astra.cpp 和 macOS Clang。
# [OUTPUT]: 换口后重连及每个 USB 拓扑下有限重试的通过记录。
# [POS]: 从普通命令行入口验证监测流程。
# [PROTOCOL]: Update this header on change, then check AGENTS.md
import argparse
import os
from pathlib import Path
import shutil
import subprocess
from tempfile import TemporaryDirectory


def run_watch(binary, environment):
    return subprocess.run(
        [binary, "watch", "unused-test-calibration.bin", "5"],
        capture_output=True, text=True, env=environment, timeout=12,
    )


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("binary", type=Path)
    options = parser.parse_args()
    tests = Path(__file__).resolve().parent
    clean_environment = dict(os.environ)
    clean_environment.pop("ASTRA_MOCK_FAIL_ALL", None)
    with TemporaryDirectory(prefix="astra-watch-test-") as temporary:
        directory = Path(temporary)
        binary = directory / "astra-capture"
        shutil.copy2(options.binary, binary)
        subprocess.run([
            "/usr/bin/clang++", "-std=c++17", "-arch", "arm64", "-dynamiclib",
            "-I", str(tests.parent), str(tests / "mock_astra.cpp"),
            "-install_name", "@rpath/libastra_capture.dylib",
            "-o", str(directory / "libastra_capture.dylib"),
        ], check=True)

        result = run_watch(binary, clean_environment)
        events = result.stdout.splitlines()
        recovered = [event for event in events if "state=valid_depth" in event]
        assert result.returncode == 0, (result.stdout, result.stderr)
        assert len(recovered) == 2 and "port=1-1 " in recovered[0] and "port=4-3 " in recovered[1], events
        assert any("state=retry" in event and "port=1-1 " in event for event in events), events
        print("PASS: transport loss, changed port, new valid depth")
        print(result.stdout, end="")

        result = run_watch(binary, dict(clean_environment, ASTRA_MOCK_FAIL_ALL="1"))
        events = result.stdout.splitlines()
        assert result.returncode == 3, (result.stdout, result.stderr)
        retry_counts = []
        for event in events:
            if "state=usb " in event:
                retry_counts.append(0)
            if "state=retry " in event:
                retry_counts[-1] += 1
        assert retry_counts == [3, 3], events
        assert result.stdout.count("state=waiting_for_usb_change ") == 2, events
        print("PASS: three attempts per topology and retry after topology change")
        print(result.stdout, end="")


if __name__ == "__main__":
    main()
