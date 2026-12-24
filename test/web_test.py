#!/usr/bin/env python3
"""Runs every example of the web app in a real browser, against tools/mock_pico.mjs.

    pip install playwright && playwright install chromium
    python3 test/web_test.py

Each one is assembled, stepped forward and back, run, and has to print what it should.
"""
import os
import re
import subprocess
import sys
import time

from playwright.sync_api import sync_playwright

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PORT = 8097
DONE = "-- exited with code 0 --"
EXPECTED = {   # the console at the end (a pattern)
    "Hello world": r"Hello from the Hazard3 RISC-V core!\n42\n" + DONE,
    "Loop: sum 1..100": r"5050\n" + DONE,
    "Recursion: factorial": r"10! = 3628800\n" + DONE,
    "Array: find the maximum": r"99\n" + DONE,
    "Timing with real cycle counts": r"mul loop cycles: \d+\nshift loop cycles: \d+\n" + DONE,
    "Blink the onboard LED": r"LED on\n.*LED off",
    "GPIO: button and LED": None,          # waits for a button
    "Heap: sbrk": r"81\n" + DONE,
    "Bit tricks (Zbb/Zbs)": r"8\n12\n8\n-2147483648\n0x78563412\n" + DONE,
    "Traps: what errors look like": r"Store access fault: 0x20010000",
}


def editor_checks(page):
    """Breakpoints follow their line, and misaligned data gets a warning."""
    failed = []
    page.click("text=Editor")
    code = page.locator("#code")
    code.fill("li t0, 1\nli t1, 2\nli t2, 3\nli a0, 10\necall")
    bps = lambda: page.evaluate("[...document.querySelectorAll('.gl.bp')].map(e => +e.dataset.line)")
    settle = lambda: page.wait_for_timeout(80)

    def check(what, want):
        settle()
        if bps() != want:
            failed.append(f"breakpoints after {what}: {bps()}, not {want}")

    settle()
    page.click('.gl[data-line="2"]')
    page.click('.gl[data-line="4"]')
    check("two clicks", [2, 4])
    code.press("Control+Home")
    code.press("Enter")
    check("a new first line", [3, 5])
    code.press("Control+Home")
    code.press("Delete")
    check("deleting it", [2, 4])
    for key in ["ArrowDown", "End", "Enter"]:   # after line 2
        code.press(key)
    check("a new line below the first breakpoint", [2, 5])
    code.press("Control+Home")
    for key in ["ArrowDown", "Shift+ArrowDown", "Delete"]:   # line 2 itself, whole
        code.press(key)
    settle()
    if 4 not in bps():
        failed.append(f"breakpoints after deleting a line: {bps()}")
    page.evaluate("document.querySelector('.gl.bp').click()")
    code.fill('.data\nmsg: .asciz "hello"\nn: .word 5\n.text\nlw t0, n\nli a0, 10\necall')
    page.click("#btnAssemble")
    settle()
    if "Line 3: .word is at" not in page.evaluate("document.querySelector('#console').textContent"):
        failed.append("no warning for a misaligned .word")
    print("ok    editor" if not failed else "FAIL  editor")
    return failed


def main():
    server = subprocess.Popen(["node", os.path.join(ROOT, "tools", "mock_pico.mjs"), str(PORT)], stdout=subprocess.DEVNULL)
    failed = []
    try:
        time.sleep(1)
        with sync_playwright() as p:
            browser = p.chromium.launch(args=["--no-sandbox"])
            page = browser.new_page(viewport={"width": 1280, "height": 850})
            errors = []
            page.on("pageerror", lambda e: errors.append(str(e)))
            page.on("console", lambda m: errors.append(m.text) if m.type == "error" else None)
            page.on("dialog", lambda d: d.accept())
            page.goto(f"http://localhost:{PORT}")
            page.wait_for_function("document.querySelector('#connText').textContent.includes('127.0.0.1')")
            click = lambda b: page.evaluate(f"document.querySelector('{b}').click()")   # also when it's disabled
            text = lambda sel: page.evaluate(f"document.querySelector('{sel}').textContent")
            names = page.evaluate("[...document.querySelector('#examples').options].map(o => o.value).filter(Boolean)")
            assert sorted(names) == sorted(EXPECTED), f"the examples changed: {names}"
            for name in names:
                page.click("text=Editor")
                page.select_option("#examples", name)
                page.click("#btnAssemble")
                page.wait_for_function("document.querySelector('#status').textContent.startsWith('Ready')")
                pcs = [text("#regs")]
                for button in ["#btnStep"] * 3 + ["#btnPrev"] * 3:
                    click(button)
                    page.wait_for_timeout(120)
                    pcs.append(text("#regs"))
                if name != "Traps: what errors look like" and pcs[0] != pcs[-1]:
                    failed.append(f"{name}: 3 steps and 3 back isn't where it started")
                click("#btnClear")
                click("#btnRun")
                want, got = EXPECTED[name], ""
                for _ in range(60):
                    page.wait_for_timeout(100)
                    got = re.sub(r"\n+", "\n", text("#console")).strip()
                    if want is None or re.search(want, got, re.S):
                        break
                else:
                    failed.append(f"{name}: the console says {got!r}")
                print("ok   " if not (failed and failed[-1].startswith(name)) else "FAIL ", name)
                click("#btnStop")
            failed += editor_checks(page)
            failed += errors
            browser.close()
        if server.poll() is not None:
            failed.append("the mock Pico crashed")
    finally:
        server.kill()
    if failed:
        sys.exit("FAILED:\n  " + "\n  ".join(failed))
    print("All examples work")


if __name__ == "__main__":
    main()
