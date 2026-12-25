#!/usr/bin/env python3
"""Run tiny EL1 guests with python3 scripts/test-cli-parallel-yields.py PATH_TO_ARM64VIZ."""

import argparse
import json
from pathlib import Path
import struct
import subprocess
import tempfile


WFI = 0xD503207F
HLT = 0xD4400000
GICD = 0xD2A10001  # mov x1, #0x08000000
PEND_SGI = [GICD, 0x52800402, 0xB9020022]  # GICD_ISPENDR0 = 1 << 5


def irq_return():
    # Enable translation so the native chain runs. The vector table starts
    # at the image base, and the L1 table identity maps the GIC and RAM.
    code = [
        0x10000000, 0xD518C000,  # VBAR_EL1 = image base
        0x91400409, 0xD5182009,  # TTBR0_EL1 = x0 + 0x1000
        0xD2800329, 0xD5182049,  # TCR_EL1 = 25
        0xD2800029, 0xD5181009, 0xD5033FDF,  # SCTLR_EL1 = 1, isb
        *PEND_SGI, 0xD50342FF, HLT,  # msr DAIFClr, #2
    ]
    code.extend([0] * (0x280 // 4 - len(code)))
    code.extend([
        0xD2A10023,  # mov x3, #0x08010000
        0xB9400C64,  # ldr w4, [x3, #12] (GICC_IAR)
        0xB9001064,  # str w4, [x3, #16] (GICC_EOIR)
        0xD69F03E0,  # eret yields with no outstanding IRQ or timer
    ])
    code.extend([0] * (0x1000 // 4 - len(code)))
    return code + [0x401, 0, 0x40000401, 0]


def timer_wait(ticks):
    # movz x3, #imm16, lsl #16
    delay = 0xD2A00003 | ((ticks >> 16) << 5)
    return [
        GICD, 0x52A10002, 0xB9010022,  # GICD_ISENABLER0 = 1 << 27
        delay, 0xD51BE303,  # mov x3, #ticks and msr CNTV_TVAL_EL0, x3
        0xD2800024, 0xD51BE324,  # CNTV_CTL_EL0 = 1
        WFI, HLT,
    ]


def secondary_wakes_primary(target=1):
    # PSCI CPU_ON starts the target at offset 32. CPU0 has no timer.
    # The worker waits for its own timer, disables it, then sends SGI 5 to CPU0.
    return [
        0x52800060, 0x72B88000, 0xD2800001 | (target << 5), 0x100000A2,
        0xD2800003, 0xD4000002, WFI, HLT,
        *timer_wait(1 << 19)[:-1],
        0xD51BE33F,  # msr CNTV_CTL_EL0, xzr
        0x528000A2, 0x72A00022, 0xB90F0022,  # GICD_SGIR = (1 << 16) | 5
        HLT,
    ]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cli", type=Path)
    cli = parser.parse_args().cli.resolve()

    def check(name, code, reason, steps, waits, pending, limit=1000, budget=1000, cpus=2):
        image.write_bytes(struct.pack(f"<{len(code)}I", *code))
        result = json.loads(subprocess.check_output([
            cli, "run-linux-trace", image, "--memory-mib", "16", "--vcpus", str(cpus),
            "--minimal-devices", "--max-steps", str(limit),
            "--total-wall-clock-budget-ms", str(budget),
        ], timeout=5))
        actual = (result["stopReason"], result["executedSteps"], result["waitForInterruptCount"],
                  result["interruptDiagnostics"]["pendingLines"])
        expected = (reason, steps, waits, pending)
        if actual != expected:
            raise AssertionError(f"{name}: expected {expected}, got {actual} at {result['pc']}")
        if result["secondaryFallbackSteps"] or result["timerFastForwardCount"]:
            raise AssertionError(f"{name}: unexpected secondary fallback or timer fast-forward")
        if result["parallelVCPUExecution"] != (cpus > 1):
            raise AssertionError(f"{name}: incorrect vCPU scheduling mode")
        print(f"{name} passed")
        return result

    with tempfile.TemporaryDirectory() as temp:
        image = Path(temp) / "Image"
        # Echo a command spanning multiple PL011 receive FIFOs. Waiting for
        # the initial ">" exercises the normal Alpine shell launch path.
        echo = [0xd2a12000, 0x528007c1, 0xb9000001,  # x0=UART, write '>'
                0xb9401801, 0x3727ffe1,             # poll FR.RXFE
                0xb9400001, 0xb9000001,             # read and echo DR
                0x7100283f, 0x54ffff61, HLT]        # loop until LF
        image.write_bytes(struct.pack(f"<{len(echo)}I", *echo))
        command = "PINECONE_INTERACTION_TRACE=1 start-pinecone-phosh"
        reply = json.loads(subprocess.check_output([
            cli, "run-linux-trace", image, "--memory-mib", "16", "--vcpus", "2",
            "--minimal-devices", "--max-steps", "2000", "--uart-input-after-output", ">",
            "--uart-input-line", command,
        ], timeout=5))
        if not reply["uartInputInjected"] or reply["uartOutputTail"] != ">" + command + "\n":
            raise AssertionError(f"truncated UART input: {reply['uartOutputTail']!r}")
        print("multi-FIFO guest command passed")

        # Reuse the translation setup and page tables, replacing the IRQ test
        # with a two-block counted loop. This exercises the actual trace defaults.
        loop = irq_return()
        loop[9:15] = [
            0xD2900002, 0x91000400, 0x14000001,  # mov x2, #32768 / add x0, x0, #1 / b .+4
            0xF1000442, 0x54FFFFA1, HLT,  # subs x2, x2, #1 / b.ne .-12
        ]
        for cpus in [1, 2]:
            result = check(f"default diagnostics ({cpus} vCPU)", loop, "halted", 131083,
                           0, [], limit=150000, cpus=cpus)
            performance = result["backendPerformance"]
            if not all((performance["nativeBasicBlockNanoseconds"],
                        performance["nativeBasicBlockSteps"],
                        performance["nativePageTableWalks"],
                        performance["ace"]["blockVisits"])):
                raise AssertionError("default diagnostics disabled native blocks, ACE or accounting")
            if not 0 < len(result["primaryHotPCs"]) <= 32:
                raise AssertionError("expected a bounded hot PC profile")
        check("runnable IRQ return", irq_return(), "halted", 18, 0, [])
        check("step limit at IRQ return", irq_return(), "yielded", 17, 0, [], limit=17)
        check("IRQ before WFI", PEND_SGI + [WFI, HLT], "halted", 5, 1, [5])
        check("unarmed WFI", [WFI, HLT], "yielded", 1, 1, [])
        # Both deadlines exceed the CLI's 10 ms wait cap. Repeated zero-step
        # yields must allow the short timer to wake and the long one to time out.
        check("timer wake", timer_wait(1 << 20), "halted", 9, 1, [27])
        check("idle timeout", timer_wait(1 << 28), "total-wall-clock-budget", 8, 1, [], budget=50)
        for target in range(1, 8):
            check(f"CPU{target} timer and IPI", secondary_wakes_primary(target),
                  "halted", 8, 1, [5], cpus=target + 1)


if __name__ == "__main__":
    main()
