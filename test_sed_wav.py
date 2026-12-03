#!/usr/bin/env python3
"""
Rockchip SED (Sound Event Detection / Baby Cry Detection) Python ctypes 离线 WAV 验证工具

功能：
  - 通过 ctypes 直接加载板端 librkaudio_detect.so，免编译快速验证算法库、模型与参数调优
  - 支持 16kHz / 16-bit PCM WAV（单声道或多声道自动抽取指定声道）
  - 统计 SNR / LSD / BCD 触发帧数、哭声时间段及 CPU RTF
  - 可选输出 3 声道调试 WAV（ch0=SNR, ch1=LSD, ch2=BCD），便于在 Audacity 中与原音频对齐分析

用法示例：
  LD_LIBRARY_PATH=. python3 test_sed_wav.py samples/babycry_30s.wav DscFc_babycry.mnn
  LD_LIBRARY_PATH=. python3 test_sed_wav.py samples/babycry_30s.wav DscFc_babycry.mnn \
      --lib ./librkaudio_detect.so --jump 20 --agc --max-gain 15 --prob 0.75 --out-wav out_3ch.wav
"""

import argparse
import ctypes
import os
import struct
import sys
import time
import wave

FRAME_SAMPLES = 256  # 固定 256 点/帧 @ 16kHz = 16ms

EN_AGC = 1 << 0
EN_AED = 1 << 1
EN_SED = 1 << 2
EN_FIR = 1 << 3
EN_SFS = 1 << 4


class RKSEDAGCParam(ctypes.Structure):
    """对齐 rkaudio_sed.h 中的 RKSEDAGCParam（新版全 float 布局，frm_num=4）"""
    _fields_ = [
        ("attack_time", ctypes.c_float),
        ("release_time", ctypes.c_float),
        ("max_gain", ctypes.c_float),
        ("max_peak", ctypes.c_float),
        ("fRth0", ctypes.c_float),
        ("fRk0", ctypes.c_float),
        ("fRth1", ctypes.c_float),
        ("bits", ctypes.c_float),
        ("frm_num", ctypes.c_float),
        ("attenuate_time", ctypes.c_float),
        ("fRth2", ctypes.c_float),
        ("fRk1", ctypes.c_float),
        ("fRk2", ctypes.c_float),
        ("fLineGainDb", ctypes.c_float),
        ("swSmL0", ctypes.c_float),
        ("swSmL1", ctypes.c_float),
        ("swSmL2", ctypes.c_float),
    ]


class RKFIRParam(ctypes.Structure):
    _fields_ = [
        ("fir_len", ctypes.c_int),
        ("fir_coeffs", ctypes.POINTER(ctypes.c_float)),
    ]


class RKSFSParam(ctypes.Structure):
    _fields_ = [
        ("sfs_enable", ctypes.c_short),
        ("Sup_Freq1", ctypes.c_int),
        ("Sup_Freq2", ctypes.c_int),
        ("Sup_Energy1", ctypes.c_float),
        ("Sup_Energy2", ctypes.c_float),
    ]


class SedAedParam(ctypes.Structure):
    _fields_ = [
        ("snr_db", ctypes.c_float),
        ("lsd_db", ctypes.c_float),
        ("policy", ctypes.c_int),
        ("smooth_param", ctypes.c_float),
    ]


class SedParam(ctypes.Structure):
    _fields_ = [
        ("frm_len", ctypes.c_int),
        ("nclass", ctypes.c_int),
        ("babycry_decision_len", ctypes.c_int),
        ("buzzer_decision_len", ctypes.c_int),
        ("glassbreaking_decision_len", ctypes.c_int),
        ("babycry_confirm_prob", ctypes.c_float),
        ("buzzer_confirm_prob", ctypes.c_float),
        ("glassbreaking_confirm_prob", ctypes.c_float),
        ("model_path", ctypes.c_char_p),
    ]


class RKAudioSedParam(ctypes.Structure):
    _fields_ = [
        ("model_en", ctypes.c_int),
        ("agc_param", ctypes.POINTER(RKSEDAGCParam)),
        ("aed_param", ctypes.POINTER(SedAedParam)),
        ("sed_param", ctypes.POINTER(SedParam)),
        ("fir_param", ctypes.POINTER(RKFIRParam)),
        ("sfs_param", ctypes.POINTER(RKSFSParam)),
    ]


class RKAudioSedRes(ctypes.Structure):
    _fields_ = [
        ("snr_res", ctypes.c_int),
        ("lsd_res", ctypes.c_int),
        ("bcd_res", ctypes.c_int),
        ("buz_res", ctypes.c_int),
        ("gbs_res", ctypes.c_int),
    ]


def load_sed_lib(lib_path: str) -> ctypes.CDLL:
    lib = ctypes.CDLL(lib_path)
    lib.rkaudio_sed_bcd_model_set.argtypes = [ctypes.c_char_p]
    lib.rkaudio_sed_bcd_model_set.restype = ctypes.c_int
    lib.rkaudio_sed_init.argtypes = [
        ctypes.c_int,
        ctypes.c_int,
        ctypes.c_int,
        ctypes.POINTER(RKAudioSedParam),
    ]
    lib.rkaudio_sed_init.restype = ctypes.c_void_p
    lib.rkaudio_sed_init_res.argtypes = [ctypes.c_void_p]
    lib.rkaudio_sed_init_res.restype = ctypes.c_ubyte
    lib.rkaudio_jump_frame_set.argtypes = [ctypes.c_void_p, ctypes.c_int]
    lib.rkaudio_jump_frame_set.restype = ctypes.c_int
    lib.rkaudio_sed_process.argtypes = [
        ctypes.c_void_p,
        ctypes.POINTER(ctypes.c_short),
        ctypes.c_int,
        ctypes.POINTER(RKAudioSedRes),
    ]
    lib.rkaudio_sed_process.restype = ctypes.c_int
    lib.rkaudio_sed_destroy.argtypes = [ctypes.c_void_p]
    lib.rkaudio_sed_destroy.restype = None
    return lib


def run_test(args: argparse.Namespace) -> int:
    if not os.path.isfile(args.wav):
        print(f"ERROR: WAV file not found: {args.wav}", file=sys.stderr)
        return 1
    if not os.path.isfile(args.model):
        print(f"ERROR: Model file not found: {args.model}", file=sys.stderr)
        return 1

    lib = load_sed_lib(args.lib)

    model_buf = ctypes.create_string_buffer(args.model.encode("utf-8"))
    ret = lib.rkaudio_sed_bcd_model_set(model_buf)
    if ret != 0:
        print(f"ERROR: rkaudio_sed_bcd_model_set failed (ret={ret})", file=sys.stderr)
        return 1

    agc = RKSEDAGCParam(
        attack_time=200.0,
        release_time=400.0,
        max_gain=args.max_gain,
        max_peak=-3.0,
        fRth0=-60.0,
        fRk0=2.0,
        fRth1=-55.0,
        bits=16.0,
        frm_num=4.0,  # 必须满足 1 < frm_num < 256，不可填 256
        attenuate_time=1000.0,
        fRth2=-25.0,
        fRk1=0.8,
        fRk2=0.4,
        fLineGainDb=-25.0,
        swSmL0=40.0,
        swSmL1=80.0,
        swSmL2=80.0,
    )
    aed = SedAedParam(snr_db=10.0, lsd_db=args.lsd_db, policy=1, smooth_param=0.9)
    sed = SedParam(
        frm_len=args.frm_len,
        nclass=1,
        babycry_decision_len=args.dec_len,
        buzzer_decision_len=100,
        glassbreaking_decision_len=30,
        babycry_confirm_prob=args.prob,
        buzzer_confirm_prob=0.50,
        glassbreaking_confirm_prob=0.98,
        model_path=ctypes.cast(model_buf, ctypes.c_char_p),
    )
    coeffs = (ctypes.c_float * 4)(
        -0.429928160597777,
        -0.816685462483343,
        0.816685462483343,
        0.429928160597777,
    )
    fir = RKFIRParam(fir_len=4, fir_coeffs=coeffs)
    sfs = RKSFSParam(
        sfs_enable=1,
        Sup_Freq1=5000,
        Sup_Freq2=-5000,
        Sup_Energy1=10000.0,
        Sup_Energy2=10000.0,
    )

    model_en = EN_AED | EN_SED | EN_FIR | EN_SFS
    if args.agc:
        model_en |= EN_AGC

    param = RKAudioSedParam(
        model_en=model_en,
        agc_param=ctypes.pointer(agc),
        aed_param=ctypes.pointer(aed),
        sed_param=ctypes.pointer(sed),
        fir_param=ctypes.pointer(fir),
        sfs_param=ctypes.pointer(sfs),
    )

    with wave.open(args.wav, "rb") as w:
        sr = w.getframerate()
        bits = w.getsampwidth() * 8
        ch = w.getnchannels()
        if sr != 16000 or bits != 16:
            print(
                f"ERROR: Expected 16000Hz 16-bit WAV, got {sr}Hz {bits}-bit {ch}ch",
                file=sys.stderr,
            )
            return 1
        if args.pick_ch < 0 or args.pick_ch >= ch:
            print(f"ERROR: --pick-ch {args.pick_ch} out of range (channels={ch})", file=sys.stderr)
            return 1

        st = lib.rkaudio_sed_init(sr, bits, 1, ctypes.pointer(param))
        if not st:
            print("ERROR: rkaudio_sed_init returned NULL", file=sys.stderr)
            return 1

        init_res = lib.rkaudio_sed_init_res(st)
        lib.rkaudio_jump_frame_set(st, args.jump)
        print(
            f"[INIT] wav={args.wav} ({sr}Hz/{bits}bit/{ch}ch, pick=ch{args.pick_ch}) | "
            f"init_res=0x{init_res:02x} | jump={args.jump} | agc={int(args.agc)} "
            f"(max_gain={args.max_gain:.1f}dB) | prob={args.prob:.2f} | "
            f"frm_len={args.frm_len} | dec_len={args.dec_len}"
        )
        if (init_res & 0x04) == 0:
            print("ERROR: SED model init failed (bit2 not set in init_res)", file=sys.stderr)
            lib.rkaudio_sed_destroy(st)
            return 1

        out_w = None
        if args.out_wav:
            out_w = wave.open(args.out_wav, "wb")
            out_w.setnchannels(3)
            out_w.setsampwidth(2)
            out_w.setframerate(sr)

        res = RKAudioSedRes()
        t0 = time.time()
        bcd_cnt = 0
        snr_cnt = 0
        lsd_cnt = 0
        bcd_segs = []
        frame_idx = 0

        try:
            while True:
                raw = w.readframes(FRAME_SAMPLES)
                if not raw:
                    break
                n_frames = len(raw) // (2 * ch)
                if n_frames < FRAME_SAMPLES:
                    break

                if ch == 1:
                    buf = (ctypes.c_short * FRAME_SAMPLES).from_buffer_copy(raw)
                else:
                    samples = struct.unpack(f"<{FRAME_SAMPLES * ch}h", raw)
                    mono = samples[args.pick_ch :: ch]
                    buf = (ctypes.c_short * FRAME_SAMPLES)(*mono)

                lib.rkaudio_sed_process(st, buf, FRAME_SAMPLES, ctypes.pointer(res))

                if res.snr_res:
                    snr_cnt += 1
                if res.lsd_res:
                    lsd_cnt += 1
                if res.bcd_res == 1:
                    bcd_cnt += 1
                    if not bcd_segs or frame_idx - bcd_segs[-1][1] > 5:
                        bcd_segs.append([frame_idx, frame_idx])
                    else:
                        bcd_segs[-1][1] = frame_idx

                if out_w is not None:
                    s_val = 10000 if res.snr_res else 0
                    l_val = 10000 if res.lsd_res else 0
                    b_val = 10000 if res.bcd_res else 0
                    out_w.writeframes(struct.pack("<hhh", s_val, l_val, b_val) * FRAME_SAMPLES)

                frame_idx += 1
        finally:
            if out_w is not None:
                out_w.close()
            lib.rkaudio_sed_destroy(st)

        dt = time.time() - t0
        audio_sec = frame_idx * FRAME_SAMPLES / sr
        rtf = dt / audio_sec if audio_sec > 0 else 0.0
        print(
            f"[DONE] frames={frame_idx} ({audio_sec:.2f}s) | wall={dt:.2f}s (RTF={rtf:.3f}) | "
            f"snr_cnt={snr_cnt} | lsd_cnt={lsd_cnt} | bcd_cnt={bcd_cnt}"
        )
        if bcd_segs:
            segs = [
                f"{a * FRAME_SAMPLES / sr:.2f}s-{b * FRAME_SAMPLES / sr:.2f}s"
                for a, b in bcd_segs
            ]
            print(f"[BCD ] {len(segs)} segment(s): " + ", ".join(segs))
        else:
            print("[BCD ] 0 segment(s)")

    return 0


def parse_args() -> argparse.Namespace:
    p = argparse.ArgumentParser(description="Rockchip SED Python ctypes 离线 WAV 验证工具")
    p.add_argument("wav", help="输入 WAV 路径（16kHz 16-bit PCM）")
    p.add_argument("model", help="模型路径（如 DscFc_babycry.mnn）")
    p.add_argument("--lib", default="./librkaudio_detect.so", help="librkaudio_detect.so 路径（默认 ./librkaudio_detect.so）")
    p.add_argument("--pick-ch", type=int, default=0, help="多声道 WAV 时抽取的声道索引（默认 0）")
    p.add_argument("--jump", type=int, default=20, help="跳帧步长 rkaudio_jump_frame_set（默认 20，追求低延迟可设为 5）")
    p.add_argument("--agc", dest="agc", action="store_true", default=True, help="开启 EN_AGC（默认开启）")
    p.add_argument("--no-agc", dest="agc", action="store_false", help="关闭 EN_AGC")
    p.add_argument("--max-gain", type=float, default=15.0, help="AGC 最大增益 dB（默认 15.0）")
    p.add_argument("--prob", type=float, default=0.75, help="babycry_confirm_prob 阈值（默认 0.75）")
    p.add_argument("--frm-len", type=int, default=90, help="滑窗总帧数 frm_len（默认 90）")
    p.add_argument("--dec-len", type=int, default=50, help="哭声确认帧数 babycry_decision_len（默认 50）")
    p.add_argument("--lsd-db", type=float, default=-35.0, help="AED 响度门限 lsd_db（默认 -35.0）")
    p.add_argument("--out-wav", default="", help="可选：输出 3 声道调试 WAV 路径（ch0=SNR, ch1=LSD, ch2=BCD）")
    return p.parse_args()


if __name__ == "__main__":
    sys.exit(run_test(parse_args()))
