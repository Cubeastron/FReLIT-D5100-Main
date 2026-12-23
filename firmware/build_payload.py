"""Build the Nikon D5100 v1.01b native 14-bit FR80 RAM payload.

Hardware-verified on Nikon D5100 / Sony IMX071 silicon:
  - Native 14-bit ADC unlock: IMX071 Still MODE 0 (22-reg diff, reg 0x00 = 0x04) + EI-155 EI_STILL
    (18 words from camera ROM 0x8FECD914, see docs/hardware-contract.md for the timing model) + EXPEED 2 D2/D3 16-bit BE DMA
    (0x4C2C, D250 = 0x2700 [9984 B/row], D274 = 0x2800, C040 = 0x3FFF, 670001F8..210 = 1.0x unity).
  - Sleep latch: 04 01 SHR=0 uses a four-row leading window (WIN_START=64, WIN_H=4)
    before PS06 PowerSave, above the active crop that starts at RAW row 8.
  - Main (14-bit): 04 00 with programmed SVR/SHR reads the full 4992x3280 BE16 array into MAIN_BUF (Slot 4).
  - Self-contained CMD_CLEANUP restores IMX071 MODE 1, EI_SEL2 (ROM 0x8FECDA70), original 670001F8..210,
    C040 = 0x3FFC, native LV Slot 5 D2/D3, APGC = 0, irq31/53, and TCB17/18 (zero flash modification).
"""
import argparse
import hashlib
import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from fr80_asm import (
    BASE,
    ORIG31,
    ORIG53,
    RESULT,
    SLOT31,
    TCB17,
    WAIT,
    FR80Code,
    critical,
    rel_call,
    restore_ps,
    restore_regs,
    save_regs,
    sys_call,
)

MAIN_BUF = 0xE7CEC000   # RAW Pool Slot 4 (32.75 MB, 3280 x 9984 BE16)
MBOX = 0xEF560000
SAVE_BASE = 0xEF560100  # +0x0C: active, +0x10: t_start, +0x20..0x3B: saved 670001F8..210
EI_STILL = 0x8FECD914   # ROM PARAM_BASE + 0x1718 (18 words, Still MODE 0)
EI_SEL2 = 0x8FECDA70    # ROM PARAM_BASE + 0x1874 (18 words, HMAX=29.0us, LV MODE 1)

# Verified IMX071 14-bit MODE 0 diff pairs (22 regs, 0x00 terminated, 46 B padded to 48 B)
PAIRS_M0 = bytes.fromhex(
    "5702 5800 5A00 5B00 5C00 6700 6800 6A00 72A8 7654 7B30 8F05 E402 "
    "1350 1401 1500 1600 1700 1800 1900 2307 2954 0000"
)
# Verified IMX071 LV MODE 1 restore pairs (18 regs, 0x00 terminated, 38 B padded to 40 B)
PAIRS_M1 = bytes.fromhex(
    "5782 5834 5A50 5B02 5C0C 67B0 6801 6A20 8F15 "
    "1332 14E8 1500 1680 170E 1844 1974 2317 2914 0000"
)


def sections(addr):
    hlp = FR80Code(addr["helpers"])
    # +0 : pkt_full_rst   [04 00, SVR=0, SPL=0, SHR=1]
    hlp.b += bytes.fromhex("040000000000010000000000")
    # +12: latch SHR=0 in a leading window outside the active crop.
    hlp.b += bytes.fromhex("040100000000000040000400")
    # +24: CMD 7 patches SVR and SHR in a private full-frame packet.
    hlp.b += bytes.fromhex("040000000000010000000000")
    # +36: pkt_m1_rst     [14 00, SVR=0, SPL=0, SHR=1]
    hlp.b += bytes.fromhex("140000000000010000000000")
    # +48: pairs_m0 (48 B)
    pairs_m0_off = len(hlp.b)
    hlp.b += PAIRS_M0 + bytes((-len(PAIRS_M0)) & 3)
    # +96: pairs_m1 (40 B)
    pairs_m1_off = len(hlp.b)
    hlp.b += PAIRS_M1 + bytes((-len(PAIRS_M1)) & 3)

    hlp.label("dly1")
    hlp.ldi(4, 1); hlp.ldi(12, 0xAB)
    hlp.label("sys")
    hlp.w(0x978C); hlp.w(0x1F40); hlp.w(0x9FA0); hlp.w(0x9720)
    dly1_at = hlp.labels["dly1"]; sys_at = hlp.labels["sys"]

    hlp.label("dly_ms")
    hlp.w(0x1781); hlp.w(0x1706)
    hlp.label("dm_loop")
    rel_call(hlp, dly1_at); hlp.w(0xA5F6); hlp.branch(0xE300, "dm_loop")
    hlp.w(0x0706); hlp.w(0x0781); hlp.w(0x9720)
    dly_ms_at = hlp.labels["dly_ms"]

    hlp.label("wait_irq53")
    hlp.w(0x1781); hlp.w(0x1706)
    hlp.load(5, RESULT + 32, 4)
    hlp.ldi(7, 2); hlp.w(0xA675)
    hlp.label("w53_loop")
    hlp.load(1, RESULT + 32, 4); hlp.w(0xAA15); hlp.branch(0xEC00, "w53_done")
    rel_call(hlp, dly1_at)
    hlp.w(0xA5F6); hlp.branch(0xE300, "w53_loop")
    hlp.label("w53_done")
    hlp.w(0x0706); hlp.w(0x0781); hlp.w(0x9720)
    wait_irq53_at = hlp.labels["wait_irq53"]

    hlp.label("refresh_hold")
    hlp.ldi(1, 30000)
    hlp.ldi(2, 0x8F960E84); hlp.w(0x1521)
    hlp.ldi(2, 0x8F960F84); hlp.w(0x1521)
    hlp.ldi(1, 0); hlp.store(1, 0x8F9D1718)
    hlp.w(0x0491); hlp.store(1, 0x8F960F6C)
    hlp.w(0x9720)
    refresh_hold_at = hlp.labels["refresh_hold"]

    hlp.label("copy_u32")
    hlp.w(0x0441); hlp.w(0x1451)
    hlp.w(0xA444); hlp.w(0xA445)
    hlp.w(0xA5F6); hlp.branch(0xE300, "copy_u32")
    hlp.w(0x9720)
    copy_u32_at = hlp.labels["copy_u32"]

    hlp.label("apply_mode")
    hlp.w(0x1781); hlp.w(0x1707)
    hlp.label("ap_lp")
    hlp.w(0x0664); hlp.w(0xA804); hlp.branch(0xE200, "ap_ei")
    hlp.w(0xA416); hlp.w(0x0665); hlp.w(0xA416)
    hlp.w(0x1706); hlp.ldi(12, 0x00125150); hlp.w(0x971C); hlp.w(0x0706)
    hlp.branch(0xE000, "ap_lp")
    hlp.label("ap_ei")
    hlp.w(0x0704)
    hlp.ldi(5, 18); hlp.ldi(12, 0x0012540C); hlp.w(0x971C)
    hlp.w(0x0781); hlp.w(0x9720)
    apply_mode_at = hlp.labels["apply_mode"]

    hlp.label("set_apgc")
    hlp.ldi(2, 0x78); hlp.w(0xAA21); hlp.branch(0xEC00, "apgc_ok")
    hlp.ldi(1, 0x78)
    hlp.label("apgc_ok")
    hlp.w(0xB431); hlp.load(5, 0x8FEFB200); hlp.ldi(2, 0x0C48A); hlp.w(0xA625); hlp.w(0xA615)
    hlp.ldi(4, 0x2C); hlp.ldi(6, 8); hlp.branch(0xE000, "write_regs")
    hlp.label("burst12")
    hlp.ldi(4, 0x00); hlp.ldi(6, 12)
    hlp.label("write_regs")
    hlp.ldi(12, 0x0012522A); hlp.w(0x970C)
    set_apgc_at = hlp.labels["set_apgc"]; burst12_at = hlp.labels["burst12"]

    hlp.label("ssbrk")
    hlp.ldi(12, 0x001EA952); hlp.w(0x970C)
    ssbrk_at = hlp.labels["ssbrk"]

    hlp.label("arm_16bit")
    hlp.ldi(2, 0x4000D200); hlp.ldi(3, 0x4000D300)
    hlp.ldi(6, 0x2700); hlp.ldi(13, 0x50); hlp.w(0x1126); hlp.w(0x1136)
    hlp.ldi(1, 0x2800); hlp.ldi(13, 0x74); hlp.w(0x1021); hlp.w(0x1031)
    hlp.ldi(13, 0x48); hlp.w(0x1024)
    hlp.w(0x8B41); hlp.w(0xA661); hlp.w(0x1031)
    hlp.ldi(1, 0x4C2C); hlp.ldi(13, 0x40); hlp.w(0x1121); hlp.w(0x1131)
    hlp.ldi(5, 0xC001); hlp.ldi(6, 0x0101); hlp.branch(0xE000, "dma_commit")

    hlp.label("restore_d2d3")
    hlp.ldi(2, 0x4000D200); hlp.ldi(3, 0x4000D300)
    hlp.ldi(1, 0x1D40); hlp.ldi(13, 0x50); hlp.w(0x1121); hlp.w(0x1131)
    hlp.ldi(1, 0x1E40); hlp.ldi(13, 0x74); hlp.w(0x1021); hlp.w(0x1031)
    hlp.ldi(4, 0x29C27000); hlp.ldi(13, 0x48); hlp.w(0x1024)
    hlp.ldi(4, 0x29C28D40); hlp.w(0x1034)
    hlp.ldi(1, 0xCC28); hlp.ldi(13, 0x40); hlp.w(0x1121); hlp.w(0x1131)
    hlp.ldi(5, 0xC003); hlp.ldi(6, 0x0103)
    hlp.label("dma_commit")
    hlp.ldi(1, 0x1000); hlp.ldi(2, 0x4000D840); hlp.w(0x1521)
    hlp.ldi(2, 0x4000C010); hlp.w(0x1525)
    hlp.ldi(2, 0x40000010); hlp.w(0x1526)
    hlp.w(0x9720)
    arm_16bit_at = hlp.labels["arm_16bit"]
    restore_d2d3_at = hlp.labels["restore_d2d3"]

    hlp.label("set_c040")
    hlp.ldi(2, 0x4000C040); hlp.ldi(3, 4)
    hlp.label("c040_lp")
    hlp.w(0x1521); hlp.w(0xA422); hlp.w(0xA5F3); hlp.branch(0xE300, "c040_lp")
    hlp.w(0x9720)
    set_c040_at = hlp.labels["set_c040"]

    hlp.label("wake_ps06")
    hlp.w(0x1781)
    hlp.ldi(4, 0x00); hlp.ldi(5, 0x04); hlp.ldi(12, 0x00125150); hlp.w(0x971C)
    hlp.ldi(6, 4); rel_call(hlp, dly_ms_at)
    hlp.w(0x0781); hlp.w(0x9720)
    wake_ps06_at = hlp.labels["wake_ps06"]

    # Standby only. The electronic shutter has already completed.
    hlp.label("enter_ps06")
    hlp.w(0x1781)
    hlp.w(0x8BB5); hlp.ldi(1, 12); hlp.w(0xA615); rel_call(hlp, burst12_at)
    rel_call(hlp, ssbrk_at)
    hlp.ldi(6, 400); rel_call(hlp, wait_irq53_at)
    hlp.ldi(4, 0x00); hlp.ldi(5, 0x06); hlp.ldi(12, 0x00125150); hlp.w(0x971C)
    hlp.w(0x0781); hlp.w(0x9720)
    enter_ps06_at = hlp.labels["enter_ps06"]

    q31 = FR80Code(addr["irq31"])
    save_regs(q31); critical(q31)
    q31.ldi(2, RESULT + 32); q31.w(0x0421); q31.w(0xA411); q31.w(0x1421)
    restore_ps(q31); restore_regs(q31)
    q31.ldi(12, ORIG31); q31.w(0x970C)

    q53 = FR80Code(addr["irq53"])
    save_regs(q53); q53.ldi(10, RESULT); critical(q53)
    q53.load(1, RESULT + 48, 2); q53.w(0xA411); q53.store(1, RESULT + 48, 2)
    restore_ps(q53); restore_regs(q53)
    q53.ldi(12, ORIG53); q53.w(0x970C)

    m = FR80Code(BASE)
    save_regs(m)
    m.ldi(8, SLOT31); m.ldi(9, 0x68000914); m.ldi(10, RESULT); m.ldi(11, addr["helpers"])

    m.w(0x0491); m.ldi(2, SAVE_BASE + 0x10); m.w(0x1421)
    rel_call(m, refresh_hold_at)

    m.ldi(2, MBOX); m.w(0x0421)
    m.ldi(3, 1); m.w(0xAA31); m.branch(0xE200, "cmd_init")
    m.ldi(3, 4); m.w(0xAA31); m.branch(0xE300, "not_cleanup"); m.jump("cmd_cleanup"); m.label("not_cleanup")
    m.ldi(2, SAVE_BASE + 0x0C); m.w(0x0422); m.ldi(3, 1); m.w(0xAA32); m.branch(0xE200, "act_ok"); m.jump("done_err"); m.label("act_ok")
    for cval, lbl in (
        (7, "cmd_start"),
        (8, "cmd_read"),
        (9, "cmd_start"),
        (10, "cmd_resume"),
        (5, "done_active"),
    ):
        skip = f"not_{cval}"
        m.ldi(3, cval); m.w(0xAA31); m.branch(0xE300, skip); m.jump(lbl); m.label(skip)
    m.jump("done_err")

    # CMD 1: INIT
    m.label("cmd_init")
    m.ldi(1, 0); m.store(1, RESULT + 32, 4); m.store(1, RESULT + 48, 2)
    m.load(1, 0x8F80C471, 1)
    m.w(0xB021); m.ldi(2, 3); m.w(0x8221); m.ldi(2, 1); m.w(0xAA21); m.branch(0xE200, "c471_ok"); m.jump("done_err"); m.label("c471_ok")
    m.w(0x0481); m.ldi(2, ORIG31); m.w(0xAA21); m.branch(0xE200, "s31_ok"); m.jump("done_err"); m.label("s31_ok")
    m.ldi(13, 0x58); m.w(0x0081); m.ldi(2, ORIG53); m.w(0xAA21); m.branch(0xE200, "s53_ok"); m.jump("done_err"); m.label("s53_ok")

    m.ldi(5, TCB17 + 8); m.ldi(6, 40)
    m.label("claim_loop")
    m.load(1, 0x8F964EA5, 1)
    m.ldi(2, 0x0E); m.w(0xAA21); m.branch(0xE200, "chk_wait")
    m.ldi(2, 0x11); m.w(0xAA21); m.branch(0xE300, "claim_retry")
    m.label("chk_wait")
    m.w(0x0451); m.ldi(2, WAIT); m.w(0xAA21); m.branch(0xE300, "claim_retry")
    sys_call(m, sys_at, 0x95, 1); m.w(0xA80C); m.branch(0xE300, "claim_retry")
    sys_call(m, sys_at, 0xDF, 0x17); m.w(0x8BC7)
    sys_call(m, sys_at, 0xC9, 1); m.w(0xA807); m.branch(0xE200, "t17_claimed")
    m.label("claim_retry")
    rel_call(m, dly1_at); m.w(0xA5F6); m.branch(0xE300, "claim_loop")
    m.jump("done_err")

    m.label("t17_claimed")
    sys_call(m, sys_at, 0xDF, 0x18)
    critical(m)
    m.ldi(1, addr["irq31"]); m.w(0x1481)
    m.ldi(1, addr["irq53"]); m.ldi(13, 0x58); m.w(0x1081)
    restore_ps(m)

    m.ldi(4, 0x670001F8); m.ldi(5, SAVE_BASE + 0x20); m.ldi(6, 7); rel_call(m, copy_u32_at)
    m.ldi(2, 0x670001F8)
    m.ldi(1, 0x00004000); m.w(0x1421); m.w(0xA442)
    m.ldi(1, 0x40004000); m.ldi(3, 5)
    m.label("u67_lp")
    m.w(0x1421); m.w(0xA442); m.w(0xA5F3); m.branch(0xE300, "u67_lp")
    m.ldi(1, 1); m.w(0x1421)

    m.ldi(1, 0x3FFF); rel_call(m, set_c040_at)
    m.ldi(6, addr["helpers"] + pairs_m0_off); m.ldi(7, EI_STILL); rel_call(m, apply_mode_at)

    m.ldi(1, 1); m.ldi(2, SAVE_BASE + 0x0C); m.w(0x1421)

    # Clear the old frame once during initialization.
    rel_call(m, wake_ps06_at)
    m.ldi(2, MBOX + 0x08); m.w(0x0421); rel_call(m, set_apgc_at)
    m.ldi(6, 6); rel_call(m, dly_ms_at)
    m.w(0x8BB5); rel_call(m, burst12_at)
    rel_call(m, ssbrk_at)
    m.ldi(6, 600); rel_call(m, wait_irq53_at)
    rel_call(m, enter_ps06_at)
    m.jump("done_active")

    # CMD 7/9: arm a single rolling exposure. The host packs SVR and SHR
    # in sensor byte order. Preserve the normal full-scan and cleanup packets.
    m.label("cmd_start")
    rel_call(m, wake_ps06_at)
    m.ldi(2, MBOX + 0x0C); m.w(0x0421); rel_call(m, set_apgc_at)
    m.ldi(6, 6); rel_call(m, dly_ms_at)
    m.load(1, MBOX + 6, 2)
    m.ldi(2, addr["helpers"] + 30); m.w(0x1521)
    m.load(1, MBOX + 4, 2)
    m.ldi(2, addr["helpers"] + 26); m.w(0x1521)

    # One standard scan, then one programmable integration. Schedule
    # normal timing for the following scan so it never repeats the long wait.
    m.w(0x8BB5); rel_call(m, burst12_at)
    rel_call(m, ssbrk_at)
    m.ldi(6, 600); rel_call(m, wait_irq53_at)
    m.w(0x8BB5); m.ldi(1, 24); m.w(0xA615); rel_call(m, burst12_at)
    rel_call(m, ssbrk_at)
    m.ldi(6, 600); rel_call(m, wait_irq53_at)
    m.w(0x8BB5); rel_call(m, burst12_at)
    m.ldi(4, MAIN_BUF); rel_call(m, arm_16bit_at)
    rel_call(m, ssbrk_at)
    m.load(1, RESULT + 32)
    m.store(1, RESULT + 36)
    m.load(1, MBOX); m.ldi(2, 9); m.w(0xAA21); m.branch(0xE300, "arm_done")
    # CMD 9 always uses SVR=2, SHR=1..1000. Stop the readout clock
    # after the last row starts integrating and before the first row ends.
    m.w(0x0495); m.ldi(6, 170)
    m.label("settle")
    rel_call(m, dly1_at)
    m.w(0x0491); m.w(0xAC51); m.w(0xAA16); m.branch(0xEC00, "settled")
    m.branch(0xE000, "settle")
    m.label("settled")
    m.load(5, RESULT + 36); m.w(0xA415)
    m.load(1, RESULT + 32); m.w(0xAA15); m.branch(0xE300, "arm_missed")
    m.ldi(4, 0); m.ldi(5, 6); m.ldi(12, 0x00125150); m.w(0x971C)
    m.w(0x0491); m.store(1, RESULT + 40)
    m.label("arm_done")
    m.jump("done_active")
    m.label("arm_missed")
    m.jump("done_err")

    # CMD 10: wait up to ~90 ms using the camera clock. Target zero
    # releases immediately. State 5 means paused, 3 means reading.
    m.label("cmd_resume")
    m.load(7, MBOX + 4); m.load(5, RESULT + 40); m.ldi(6, 45)
    m.label("check_hold")
    m.w(0x0491); m.w(0xAC51); m.w(0xAA17); m.branch(0xEC00, "resume")
    rel_call(m, dly1_at)
    m.w(0xA5F6); m.branch(0xE300, "check_hold")
    m.ldi(1, 5); m.jump("write_status")
    m.label("resume")
    rel_call(m, wake_ps06_at)

    # CMD 8: wait for the same IRQ target across bounded USB calls.
    # State 3 asks the host to poll again. A missed frame must never be
    # delivered as a valid exposure, since DMA may have overwritten it.
    m.label("cmd_read")
    m.ldi(6, 240)
    m.load(5, RESULT + 36)
    m.ldi(7, 2); m.w(0xA675)
    m.label("wait_frame")
    m.load(1, RESULT + 32); m.w(0xAA15); m.branch(0xEC00, "frame_end")
    rel_call(m, dly1_at)
    m.w(0xA5F6); m.branch(0xE300, "wait_frame")
    m.ldi(1, 3); m.jump("write_status")
    m.label("frame_end")
    m.w(0xAA15); m.branch(0xE200, "on_time")
    m.ldi(1, 2); m.branch(0xE000, "restore_frame")
    m.label("on_time")
    m.ldi(1, 1)
    m.label("restore_frame")
    m.w(0x1701)
    rel_call(m, restore_d2d3_at)
    m.ldi(6, 400); rel_call(m, wait_irq53_at)
    m.ldi(6, 400); rel_call(m, wait_irq53_at)
    rel_call(m, enter_ps06_at)
    m.w(0x0701)
    m.jump("write_status")

    # CMD 4: SELF-CONTAINED CLEANUP
    m.label("cmd_cleanup")
    m.ldi(2, SAVE_BASE + 0x0C); m.w(0x0421); m.ldi(3, 1); m.w(0xAA31); m.branch(0xE200, "cc_go"); m.jump("done_clean"); m.label("cc_go")
    rel_call(m, wake_ps06_at)
    m.ldi(6, addr["helpers"] + pairs_m1_off); m.ldi(7, EI_SEL2); rel_call(m, apply_mode_at)
    m.ldi(4, SAVE_BASE + 0x20); m.ldi(5, 0x670001F8); m.ldi(6, 7); rel_call(m, copy_u32_at)
    m.ldi(1, 0x3FFC); rel_call(m, set_c040_at)
    rel_call(m, restore_d2d3_at)
    m.ldi(1, 0); rel_call(m, set_apgc_at)
    m.ldi(6, 6); rel_call(m, dly_ms_at)
    m.w(0x8BB5); m.ldi(1, 36); m.w(0xA615); rel_call(m, burst12_at)
    rel_call(m, ssbrk_at)
    m.ldi(6, 600); rel_call(m, wait_irq53_at)

    critical(m)
    m.ldi(1, ORIG31); m.w(0x1481)
    m.ldi(1, ORIG53); m.ldi(13, 0x58); m.w(0x1081)
    restore_ps(m)

    m.ldi(6, 40); rel_call(m, dly_ms_at)
    sys_call(m, sys_at, 0xDD, 0x17)
    sys_call(m, sys_at, 0xDD, 0x18)
    m.ldi(1, 0); m.ldi(2, SAVE_BASE + 0x0C); m.w(0x1421)
    m.branch(0xE000, "done_clean")

    # Status writeback
    m.label("done_err")
    m.ldi(1, 2); m.branch(0xE000, "write_status")
    m.label("done_active")
    m.ldi(1, 1); m.branch(0xE000, "write_status")
    m.label("done_clean")
    m.ldi(1, 4)

    m.label("write_status")
    m.ldi(2, MBOX + 0x20); m.w(0x1421); m.w(0xA442)
    m.w(0x0421); m.w(0xA411); m.w(0x1421); m.w(0xA442)
    m.ldi(3, MBOX); m.w(0x0431); m.w(0x1421); m.w(0xA442)
    m.w(0x0491); m.ldi(3, SAVE_BASE + 0x10); m.w(0x0433); m.w(0xAC31)
    m.w(0x1421); m.w(0xA442)
    m.load(1, RESULT + 48, 2); m.w(0x1421); m.w(0xA442)
    m.load(1, RESULT + 32, 4); m.w(0x1421); m.w(0xA442)
    m.ldi(3, 0x8F9D1720); m.w(0x0531); m.w(0x1421); m.w(0xA442)
    m.ldi(3, 0x8F960E84); m.w(0x0531); m.w(0x1421)

    restore_regs(m)
    m.ldi(0, 0x0012AEC2); m.w(0xB310); m.w(0x9720)
    return {"main": m, "helpers": hlp, "irq31": q31, "irq53": q53}


def build_blob():
    order = ["main", "helpers", "irq31", "irq53"]
    addr = {k: BASE for k in order}
    for _ in range(12):
        secs = sections(addr)
        nxt = {}
        cur = BASE
        for k in order:
            nxt[k] = cur
            cur += (len(secs[k].b) + 3) & ~3
        if nxt == addr:
            break
        addr = nxt
    secs = sections(addr)
    total = (addr["irq53"] - BASE) + len(secs["irq53"].b)
    assert total <= RESULT - BASE, f"Blob too large: {total} > {RESULT - BASE}"
    blob = bytearray(0x700)
    for k in order:
        raw = secs[k].finish()
        off = addr[k] - BASE
        blob[off : off + len(raw)] = raw
    return bytes(blob), total, {k: hex(addr[k]) for k in order}


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    # Keep the old full-frame build command working.
    parser.add_argument("--main-only", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument("--output", type=Path, help="Write the payload to this file")
    args = parser.parse_args()
    output = args.output or Path(__file__).with_name("vcmos_d5100_main_raw14.bin")
    blob, total, layout = build_blob()
    sha = hashlib.sha256(blob).hexdigest()
    output.write_bytes(blob)
    meta = {
        "code_bytes": total,
        "budget_bytes": RESULT - BASE,
        "blob_bytes": len(blob),
        "sha256": sha,
        "layout": layout,
    }
    output.with_suffix(".json").write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8")
    print(f"Built {output.name}: code={total}B / {RESULT - BASE}B, sha256={sha}")


if __name__ == "__main__":
    main()
