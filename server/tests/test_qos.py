# SPDX-License-Identifier: GPL-3.0-or-later
"""Unit tests for adaptive in-band QoS (RttCalculator and AdaptiveQoS)."""
from streamand.qos import AdaptiveQoS, RttCalculator


def ack_delay(q, seq, t_send, delay_ms):
    q.on_send(seq, t_send)
    return q.on_ack(seq, t_send + delay_ms / 1000.0)


def test_rtt_calculator_tracks_min_and_raises_stable_floor():
    rtt = RttCalculator()
    rtt.update(120.0)
    assert rtt.get_rtt() == 120.0
    rtt.update(20.0)
    assert rtt.get_rtt() == 20.0

    # Rising floor (older half lower than recent half by > 10 ms) must not raise baseline.
    for _ in range(9):
        rtt.update(20.0)
    for _ in range(10):
        rtt.update(80.0)
    assert rtt.get_rtt() == 20.0

    # Stable higher floor over full window raises baseline gradually (<= MAX_INCREASE_MS).
    for _ in range(20):
        rtt.update(180.0)
    assert rtt.get_rtt() == 70.0  # 20 + min((180 - 20) / 2, 50)


def test_single_spike_does_not_degrade():
    q = AdaptiveQoS(base_quality=80, video_quality=60, max_fps=30)
    ack_delay(q, 1, 0.0, 20.0)
    assert not ack_delay(q, 2, 1.0, 270.0)  # 250 ms excess, 1st bad sample
    assert (q.quality, q.vquality, q.fps) == (80, 60, 30)
    assert not ack_delay(q, 3, 2.0, 20.0)  # clean ACK resets consecutive_bad
    assert q.consecutive_bad == 0


def test_confirmed_congestion_cuts_quality_first_then_fps():
    q = AdaptiveQoS(base_quality=80, video_quality=60, max_fps=30, min_quality=40, min_fps=6)
    ack_delay(q, 0, 0.0, 20.0)

    # 2 consecutive bad ACKs (250 ms excess) reduce quality first while keeping FPS at 30.
    assert not ack_delay(q, 1, 1.0, 270.0)
    assert ack_delay(q, 2, 2.0, 270.0)
    assert q.quality < 80
    assert q.vquality < 60
    assert q.fps == 30

    # Sustained growing queue drives quality to floor, then lowers FPS down to min_fps.
    t = 5.0
    seq = 3
    for i in range(30):
        ack_delay(q, seq, t, 370.0 + i * 15.0)
        seq += 1
        t += 2.1
    assert q.quality == 40
    assert q.fps == 6

    # Severe delay (>= 1000 ms excess) halves FPS immediately.
    q2 = AdaptiveQoS(base_quality=80, video_quality=60, max_fps=30, min_fps=6)
    ack_delay(q2, 0, 0.0, 20.0)
    assert ack_delay(q2, 1, 1.0, 1200.0)
    assert q2.fps == 15


def test_recovery_and_restore_guard():
    q = AdaptiveQoS(base_quality=80, video_quality=60, max_fps=30, min_fps=6)
    ack_delay(q, 0, 0.0, 20.0)
    ack_delay(q, 1, 1.0, 1200.0)  # severe spike -> fps 15, remembers 30
    assert q.fps == 15
    assert q.fps_before_congestion == 30

    # 2 clean ACKs restore fps_before_congestion and start restore guard.
    assert not ack_delay(q, 2, 2.0, 20.0)
    assert ack_delay(q, 3, 3.0, 20.0)
    assert q.fps == 30
    assert q.samples_since_restore == 0

    # A 600+ ms spike within guard window triggers fast rollback and lowers saved cap.
    assert ack_delay(q, 4, 4.0, 650.0)
    assert q.fps == 15
    assert q.fps_before_congestion == 23  # 30 - 30 // 4
    assert q.samples_since_restore is None

    # Recover FPS and then gradually restore quality after cooldown.
    ack_delay(q, 5, 5.0, 20.0)
    ack_delay(q, 6, 6.0, 20.0)
    assert q.fps == 23
    t = 10.0
    seq = 7
    for _ in range(40):
        ack_delay(q, seq, t, 20.0)
        seq += 1
        t += 2.5
    assert (q.quality, q.vquality, q.fps) == (80, 60, 30)


def test_stall_brake_and_no_double_penalty():
    q = AdaptiveQoS(base_quality=80, video_quality=60, max_fps=30, min_fps=6)
    ack_delay(q, 0, 0.0, 20.0)
    q.on_send(1, 1.0)

    assert not q.check_stall(2.9)
    assert q.check_stall(3.0)  # 2.0 s elapsed
    assert q.fps == 15
    assert q.quality == 70
    assert q.vquality == 50

    assert not q.check_stall(3.5)  # same tick
    assert q.check_stall(4.0)  # 3.0 s elapsed -> second brake
    assert q.fps == 7
    assert q.quality == 60

    # Late ACK for braked seq must not double-reduce or pollute baseline RTT.
    assert not q.on_ack(1, 4.5)
    assert q.fps == 7
    assert q.quality == 60
    assert q.rtt.get_rtt() == 20.0


def test_force_sharp_and_bounds():
    q = AdaptiveQoS(base_quality=50, video_quality=45, max_fps=10, min_quality=70, min_fps=20)
    assert q.min_quality == 50
    assert q.min_fps == 10
    assert q.next_interval(None) == 0.0
    assert q.next_interval(20) == 0.1

    ack_delay(q, 0, 0.0, 20.0)
    ack_delay(q, 1, 1.0, 1200.0)
    assert q.fps == 10
    q2 = AdaptiveQoS(base_quality=80, video_quality=60, max_fps=30)
    ack_delay(q2, 0, 0.0, 20.0)
    ack_delay(q2, 1, 1.0, 1200.0)
    assert q2.frame_quality(is_video=False, force_sharp=False) < 80
    assert q2.frame_quality(is_video=True, force_sharp=False) < 60
    assert q2.frame_quality(is_video=False, force_sharp=True) == 80
    assert q2.frame_quality(is_video=True, force_sharp=True) == 80
    assert q2.next_interval(None) == 1.0 / q2.fps
    assert q2.next_interval(20) == 1.0 / min(20, q2.fps)
    assert 'q=' in q2.summary() and 'fps=' in q2.summary() and 'rtt=' in q2.summary()


def test_on_ack_passthrough_updates_rtt_only():
    q = AdaptiveQoS(base_quality=80, video_quality=60, max_fps=30)
    q.on_send(1, 0.0)
    q.on_ack_passthrough(1, 0.015)
    assert abs(q.rtt.get_rtt() - 15.0) < 0.01
    q.on_send(2, 1.0)
    q.on_ack_passthrough(2, 2.5)  # huge delay in passthrough mode
    q.on_send(3, 3.0)
    q.on_ack_passthrough(3, 4.5)
    assert (q.quality, q.vquality, q.fps) == (80, 60, 30)


def test_h264_abr_cuts_bitrate_before_fps_and_recovers_fps_first():
    q = AdaptiveQoS(base_quality=80, video_quality=60, max_fps=60)
    q.on_send(0, 0.0)
    q.on_ack_h264(0, 0.010)  # 10 ms baseline
    assert q.h264_target_bitrate() is None
    assert q.h264_fps_div == 1

    # Single 400 ms Wi-Fi wakeup spike must not trigger ABR.
    q.on_send(1, 0.5)
    assert not q.on_ack_h264(1, 0.910)
    assert q.h264_target_bitrate() is None
    assert q.h264_fps_div == 1

    # A burst of severe ACKs (>= 1000 ms excess) within one cooldown cuts at most 1 tier.
    q.on_send(2, 1.0)
    assert q.on_ack_h264(2, 2.100)
    assert q.h264_target_bitrate() == 1200_000
    q.on_send(3, 1.1)
    assert not q.on_ack_h264(3, 2.200)
    q.on_send(4, 1.2)
    assert not q.on_ack_h264(4, 2.300)
    assert q.h264_target_bitrate() == 1200_000
    assert q.h264_fps_div == 1

    # A single Wi-Fi burst returning 10 delayed ACKs within 50 ms must not trigger ABR.
    for i in range(10):
        q.on_send(5 + i, 4.5)
        assert not q.on_ack_h264(5 + i, 4.760 + i * 0.005)
    assert q.h264_target_bitrate() == 1200_000
    assert q.h264_fps_div == 1

    # Sustained growing queue (>= 0.8 s across 6 ACKs) cuts bitrate first.
    t, seq, delay_s = 6.0, 20, 0.260
    for want in (700_000, 400_000):
        changed = False
        for _ in range(q.H264_BAD_SAMPLES):
            q.on_send(seq, t)
            changed = q.on_ack_h264(seq, t + delay_s) or changed
            seq += 1
            t += 0.2
            delay_s += 0.020
        assert changed
        assert q.h264_target_bitrate() == want
        assert q.h264_fps_div == 1
        t += q.H264_CUT_COOLDOWN_S + 0.2

    # Still severely congested at 400k (>= 500 ms excess across >= 1.5 s and 8 ACKs) -> halve FPS.
    delay_s = q.rtt.get_rtt() / 1000.0 + 0.600
    changed = False
    for _ in range(q.H264_FPS_CUT_BAD_SAMPLES):
        q.on_send(seq, t)
        changed = q.on_ack_h264(seq, t + delay_s) or changed
        seq += 1
        t += 0.25
        delay_s += 0.020
    assert changed
    assert q.h264_target_bitrate() == 400_000
    assert q.h264_fps_div == 2
    assert 'h264=400k/2x' in q.h264_summary()
    t += q.H264_RECOVER_COOLDOWN_S + 0.5

    # Clean ACKs restore FPS fluidity first, then climb bitrate back to passthrough.
    for want_tier, want_div in ((3, 1), (2, 1), (1, 1), (0, 1)):
        for _ in range(q.H264_RECOVER_SAMPLES):
            q.on_send(seq, t)
            changed = q.on_ack_h264(seq, t + 0.012)
            seq += 1
            t += 0.25
        assert changed
        assert (q.h264_tier, q.h264_fps_div) == (want_tier, want_div)
    assert q.h264_target_bitrate() is None
    assert 'h264=pass' in q.h264_summary()


def test_h264_stall_steps_down_bitrate():
    q = AdaptiveQoS(base_quality=80, video_quality=60, max_fps=60)
    q.on_send(0, 0.0)
    q.on_ack_h264(0, 0.010)
    q.on_send(1, 1.0)
    q.on_send(2, 1.02)

    assert not q.check_stall_h264(2.9)
    assert q.check_stall_h264(3.0)  # 2.0 s elapsed -> tier 1 (1200k)
    assert q.h264_target_bitrate() == 1200_000
    assert q.h264_fps_div == 1

    # Late ACK for the braked seq must not double-penalize or pollute baseline RTT.
    assert not q.on_ack_h264(1, 3.01)
    # Next queued seq from the same stall must respect H264_CUT_COOLDOWN_S.
    assert not q.check_stall_h264(3.02)
    assert q.h264_target_bitrate() == 1200_000
    assert q.rtt.get_rtt() == 10.0
