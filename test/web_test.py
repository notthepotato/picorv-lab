#!/usr/bin/env python3
"""Runs every example of the web app in a real browser: against tools/mock_pico.mjs, and without any
Pico, from the file itself.

    pip install playwright && playwright install chromium
    python3 test/web_test.py

Each one is assembled, stepped forward and back, run, and has to print what it should.
"""
import concurrent.futures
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
    "Blink the onboard LED": DONE,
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


def simulator_checks(page):
    """What only the page's own simulator has to get right: it shares the page's thread, and has a board to show."""
    failed = []
    text = lambda sel: page.evaluate(f"document.querySelector('{sel}').textContent")
    click = lambda b: page.evaluate(f"document.querySelector('{b}').click()")

    def run(source, breakpoints=()):
        page.click("text=Editor")
        page.fill("#code", source)
        page.wait_for_timeout(80)
        page.evaluate("document.querySelectorAll('.gl.bp').forEach(e => e.click())")
        for line in breakpoints:
            page.click(f'.gl[data-line="{line}"]')
        click("#btnAssemble")
        page.wait_for_function("document.querySelector('#status').textContent.startsWith('Ready')")
        click("#btnClear")
        click("#btnRun")

    def wait(what, js):
        try:
            page.wait_for_function(js, timeout=6000)
        except Exception:
            failed.append(f"simulator: {what}. Status: {text('#status')!r}, console: {text('#console')[-200:]!r}, board: {text('#board')!r}")

    status = lambda s: f"document.querySelector('#status').textContent === '{s}'"
    run("j .")
    page.wait_for_timeout(400)
    click("#btnStop")
    wait("Stop stops an endless loop", status("Paused (stopped)"))
    run("main: li a0, 1\nli a1, 12345678\necall\nj main")
    page.wait_for_timeout(1500)
    t = time.time()
    click("#btnStop")
    wait("Stop works while it prints without end", status("Paused (stopped)"))
    if time.time() - t > 1.5:
        failed.append(f"simulator: the page took {time.time() - t:.1f} s to stop a program that prints")
    run("li a0, 0x100\nli a1, 60000\necall")
    wait("sleeping shows", status("Running (sleeping)"))
    click("#btnStop")
    wait("Stop ends a sleep", status("Paused (stopped)"))
    run("li s0, 3\nmain: li a0, 11\nli a1, 'x'\necall\naddi s0, s0, -1\nbnez s0, main\nli a0, 10\necall", [5])
    for n in range(1, 4):
        wait(f"breakpoint after an ecall, time {n}", status("Paused (breakpoint)") + f" && document.querySelector('#console').textContent === '{'x' * n}'")
        click("#btnRun")
    wait("and on to the end", status("Exited (code 0)"))
    page.evaluate("document.querySelectorAll('.gl.bp').forEach(e => e.click())")

    page.click("text=Editor")
    page.select_option("#examples", "GPIO: button and LED")
    click("#btnAssemble")
    page.wait_for_timeout(200)
    click("#btnRun")
    board = lambda s: f"document.querySelector('#board').textContent.includes('{s}')"
    wait("the pull-up", board("GP14 in: high") + " && " + board("GP15 out: low"))
    page.click('[data-pin="14"]')
    wait("the button lights the LED", board("GP14 in: low") + " && " + board("GP15 out: high"))
    page.click('[data-pin="14"]')
    wait("and lets go", board("GP15 out: low"))
    click("#btnStop")
    run("li a0, 10\necall")
    wait("no board for a program that doesn't use it", status("Exited (code 0)") + " && document.querySelector('#board').hidden")
    # a link with a program in it, opened by someone who has never been here, and by someone with work of their own
    page.click("text=Editor")
    program = "# caf\u00e9 \u2713\nli a0, 10\necall\n"
    page.fill("#code", program)
    page.evaluate("navigator.clipboard ? navigator.clipboard.writeText = async (t) => { window.copied = t; } : 0")
    page.click("#btnShare")
    page.wait_for_function("window.copied")
    link = page.evaluate("window.copied")
    if not link.startswith("https://notthepotato.github.io/picorv-lab/#code="):
        failed.append(f"simulator: the link is {link}")
    for own, asks in [(None, False), ("# my own work", True)]:
        other = page.context.browser.new_page()
        asked = []
        other.on("dialog", lambda d: (asked.append(d.message), d.dismiss()))
        other.goto(page.url)
        if own:
            other.fill("#code", own)
        other.evaluate(f"location.hash = '{link.split('#')[1]}'")
        other.wait_for_timeout(300)
        if other.input_value("#code") != (own or program) or bool(asked) != asks or "#" in other.url:
            failed.append(f"simulator: a link gave {other.input_value('#code')!r}, asked {asked}")
        other.evaluate(f"location.hash = '{link.split('#')[1][:-9]}'")
        other.wait_for_timeout(300)
        if "damaged" not in other.evaluate("document.querySelector('#toast').textContent"):
            failed.append("simulator: a link that was cut off isn't noticed")
        other.close()
    print("ok    simulator" if not failed else "FAIL  simulator")
    return failed


def test(with_pico):
    server = subprocess.Popen(["node", os.path.join(ROOT, "tools", "mock_pico.mjs"), str(PORT)], stdout=subprocess.DEVNULL) if with_pico else None
    failed = []
    try:
        time.sleep(1 if server else 0)
        with sync_playwright() as p:
            browser = p.chromium.launch(args=["--no-sandbox"])
            page = browser.new_page(viewport={"width": 1280, "height": 850})
            errors = []
            page.on("pageerror", lambda e: errors.append(str(e)))
            page.on("console", lambda m: errors.append(m.text) if m.type == "error" else None)
            page.on("dialog", lambda d: d.accept())
            page.goto(f"http://localhost:{PORT}" if with_pico else f"file://{ROOT}/web/index.html")
            shown = "127.0.0.1" if with_pico else "simulator"
            page.wait_for_function(f"document.querySelector('#connText').textContent.includes('{shown}')")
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
            if not with_pico:
                failed += simulator_checks(page)
            failed += errors
            browser.close()
        if server and server.poll() is not None:
            failed.append("the mock Pico crashed")
    finally:
        if server:
            server.kill()
    return [("" if with_pico else "Without a Pico: ") + f for f in failed]


def main():
    with concurrent.futures.ProcessPoolExecutor(2) as pool:
        failed = sum(pool.map(test, [True, False]), [])
    if failed:
        sys.exit("FAILED:\n  " + "\n  ".join(failed))
    print("All examples work")


if __name__ == "__main__":
    main()
