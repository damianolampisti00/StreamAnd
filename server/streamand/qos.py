# SPDX-License-Identifier: GPL-3.0-or-later
"""In-band adaptive QoS modeled on RustDesk's video_qos.

Tracks ACK round-trip delay over the shared video socket (no extra wire
messages required), estimates the baseline RTT, and cuts JPEG quality before
FPS when the queue in front of ACKs grows.
"""
from collections import deque


class RttCalculator:
    """Tracks the baseline RTT as a minimum over a sliding window."""

    WINDOW_SAMPLES = 20
    MAX_INCREASE_MS = 50.0
    FLOOR_TOLERANCE_MS = 10.0

    def __init__(self):
        self.baseline = None
        self.samples = deque(maxlen=self.WINDOW_SAMPLES)

    def update(self, delay_ms):
        self.samples.append(delay_ms)
        self.baseline = delay_ms if self.baseline is None else min(self.baseline, delay_ms)
        if len(self.samples) < self.WINDOW_SAMPLES:
            return
        half = self.WINDOW_SAMPLES // 2
        vals = list(self.samples)
        older_min = min(vals[:half])
        recent_min = min(vals[half:])
        # A rising floor can mean a growing queue; wait for it to settle.
        if recent_min > older_min + self.FLOOR_TOLERANCE_MS:
            return
        rise = min(older_min, recent_min) - self.baseline
        if rise > 0:
            self.baseline += max(1.0, min(rise / 2.0, self.MAX_INCREASE_MS))

    def get_rtt(self):
        return 0.0 if self.baseline is None else self.baseline


class AdaptiveQoS:
    """Adapts JPEG quality and frame rate from in-flight frame ACK delays."""

    DELAY_THRESHOLD_MS = 150.0
    SEVERE_DELAY_MS = 1000.0
    FAILED_RESTORE_MS = 600.0
    RESTORE_GUARD_SAMPLES = 5
    QUALITY_COOLDOWN_S = 2.0
    STALL_THRESHOLD_S = 2.0
    STALL_STEP_S = 1.0
    MAX_IN_FLIGHT = 64

    H264_TIERS = (None, 1200_000, 700_000, 400_000)
    H264_DELAY_THRESHOLD_MS = 200.0
    H264_SEVERE_DELAY_MS = 1000.0
    H264_CLEAN_THRESHOLD_MS = 120.0
    H264_CUT_COOLDOWN_S = 3.0
    H264_RECOVER_COOLDOWN_S = 10.0
    H264_RECOVER_MAX_COOLDOWN_S = 30.0
    H264_RECOVER_SAMPLES = 60
    H264_STALL_THRESHOLD_S = 2.0
    H264_BAD_SAMPLES = 6
    H264_BAD_DURATION_S = 0.8
    H264_FPS_CUT_BAD_SAMPLES = 8
    H264_FPS_CUT_DELAY_MS = 500.0
    H264_FPS_CUT_DURATION_S = 1.5

    def __init__(self, base_quality=80, video_quality=60, max_fps=30,
                 min_quality=40, min_video_quality=35, min_fps=6):
        self.base_quality = int(base_quality)
        self.video_quality = int(video_quality)
        self.max_fps = max(1, int(max_fps))
        self.min_quality = min(int(min_quality), self.base_quality)
        self.min_video_quality = min(int(min_video_quality), self.video_quality)
        self.min_fps = min(max(1, int(min_fps)), self.max_fps)
        self.reset()

    def reset(self):
        self.rtt = RttCalculator()
        self.quality = self.base_quality
        self.vquality = self.video_quality
        self.fps = self.max_fps
        self.consecutive_bad = 0
        self.good_samples = 0
        self.last_quality_cut = -self.QUALITY_COOLDOWN_S
        self.fps_before_congestion = None
        self.samples_since_restore = None
        self.in_flight = {}
        self.stall_seq = None
        self.stall_ticks = 0
        self.braked_seqs = set()
        self.h264_tier = 0
        self.h264_fps_div = 1
        self.h264_bad = 0
        self.h264_bad_since = None
        self.h264_fps_bad_since = None
        self.h264_good = 0
        self.h264_last_change = -self.H264_RECOVER_COOLDOWN_S
        self.h264_recover_cooldown = self.H264_RECOVER_COOLDOWN_S
        self.h264_last_recover = -self.H264_RECOVER_MAX_COOLDOWN_S

    def on_send(self, seq, now):
        if len(self.in_flight) >= self.MAX_IN_FLIGHT:
            oldest = min(self.in_flight, key=self.in_flight.get)
            self.cancel_send(oldest)
        self.in_flight[seq] = now

    def cancel_send(self, seq):
        self.in_flight.pop(seq, None)
        self.braked_seqs.discard(seq)
        if seq == self.stall_seq:
            self.stall_seq = None
            self.stall_ticks = 0

    def on_ack_passthrough(self, seq, now):
        """Update baseline RTT in H.264 passthrough mode without touching JPEG QoS."""
        t0 = self.in_flight.pop(seq, None)
        if t0 is None:
            return
        self.braked_seqs.discard(seq)
        if seq == self.stall_seq:
            self.stall_seq = None
            self.stall_ticks = 0
        self.rtt.update(max(0.0, (now - t0) * 1000.0))

    def on_ack_h264(self, seq, now):
        """Adapt H.264 bitrate (cutting quality before FPS) from ACK delay."""
        t0 = self.in_flight.pop(seq, None)
        if t0 is None:
            return False
        braked = seq in self.braked_seqs
        self.braked_seqs.discard(seq)
        if seq == self.stall_seq:
            self.stall_seq = None
            self.stall_ticks = 0
        delay_ms = max(0.0, (now - t0) * 1000.0)
        if not braked:
            self.rtt.update(delay_ms)
        excess = max(0.0, delay_ms - self.rtt.get_rtt())
        before = (self.h264_tier, self.h264_fps_div)
        if excess >= self.H264_DELAY_THRESHOLD_MS and not braked:
            self.h264_good = 0
            self.h264_bad += 1
            if self.h264_bad_since is None:
                self.h264_bad_since = now
            if self.h264_tier == len(self.H264_TIERS) - 1 and excess >= self.H264_FPS_CUT_DELAY_MS:
                if self.h264_fps_bad_since is None:
                    self.h264_fps_bad_since = now
            else:
                self.h264_fps_bad_since = None
            sustained = (self.h264_bad >= self.H264_BAD_SAMPLES
                         and now - self.h264_bad_since >= self.H264_BAD_DURATION_S)
            fps_sustained = (self.h264_fps_bad_since is not None
                             and self.h264_bad >= self.H264_FPS_CUT_BAD_SAMPLES
                             and now - self.h264_fps_bad_since >= self.H264_FPS_CUT_DURATION_S)
            if ((sustained or excess >= self.H264_SEVERE_DELAY_MS)
                    and now - self.h264_last_change >= self.H264_CUT_COOLDOWN_S):
                if self.h264_tier < len(self.H264_TIERS) - 1:
                    self.h264_tier += 1
                elif self.h264_fps_div == 1 and (fps_sustained or excess >= self.H264_SEVERE_DELAY_MS):
                    self.h264_fps_div = 2
                if (self.h264_tier, self.h264_fps_div) != before:
                    if now - self.h264_last_recover < self.H264_RECOVER_COOLDOWN_S:
                        self.h264_recover_cooldown = min(
                            self.H264_RECOVER_MAX_COOLDOWN_S, self.h264_recover_cooldown * 2.0)
                    self.h264_last_change = now
                    self.h264_bad = 0
                    self.h264_bad_since = None
                    self.h264_fps_bad_since = None
        elif excess < self.H264_CLEAN_THRESHOLD_MS:
            self.h264_bad = 0
            self.h264_bad_since = None
            self.h264_fps_bad_since = None
            self.h264_good += 1
            if ((self.h264_tier > 0 or self.h264_fps_div > 1)
                    and self.h264_good >= self.H264_RECOVER_SAMPLES
                    and now - self.h264_last_change >= self.h264_recover_cooldown):
                if self.h264_fps_div > 1:
                    self.h264_fps_div = 1
                else:
                    self.h264_tier -= 1
                self.h264_last_change = now
                self.h264_last_recover = now
                self.h264_good = 0
                if (self.h264_tier, self.h264_fps_div) == (0, 1):
                    self.h264_recover_cooldown = self.H264_RECOVER_COOLDOWN_S
        return (self.h264_tier, self.h264_fps_div) != before

    def check_stall_h264(self, now):
        if not self.in_flight:
            return False
        seq, t0 = min(self.in_flight.items(), key=lambda kv: kv[1])
        elapsed = now - t0
        if elapsed < self.H264_STALL_THRESHOLD_S:
            return False
        ticks = 1 + int((elapsed - self.H264_STALL_THRESHOLD_S) // self.STALL_STEP_S)
        if seq != self.stall_seq:
            self.stall_seq = seq
            self.stall_ticks = 0
        if ticks <= self.stall_ticks:
            return False
        self.stall_ticks = ticks
        self.braked_seqs.add(seq)
        if now - self.h264_last_change < self.H264_CUT_COOLDOWN_S:
            return False
        before = (self.h264_tier, self.h264_fps_div)
        if self.h264_tier < len(self.H264_TIERS) - 1:
            self.h264_tier += 1
        else:
            self.h264_fps_div = 2
        self.h264_good = 0
        self.h264_bad = 0
        self.h264_bad_since = None
        self.h264_fps_bad_since = None
        self.h264_last_change = now
        return (self.h264_tier, self.h264_fps_div) != before

    def h264_target_bitrate(self):
        return self.H264_TIERS[self.h264_tier]

    def h264_summary(self):
        br = self.h264_target_bitrate()
        mode = 'pass' if br is None else '%dk/%dx' % (br // 1000, self.h264_fps_div)
        return 'h264=%s rtt=%.0fms' % (mode, self.rtt.get_rtt())

    def on_ack(self, seq, now):
        t0 = self.in_flight.pop(seq, None)
        if t0 is None:
            return False
        braked = seq in self.braked_seqs
        self.braked_seqs.discard(seq)
        if seq == self.stall_seq:
            self.stall_seq = None
            self.stall_ticks = 0
        delay_ms = max(0.0, (now - t0) * 1000.0)
        if not braked:
            self.rtt.update(delay_ms)
        excess = max(0.0, delay_ms - self.rtt.get_rtt())
        if self.samples_since_restore is not None:
            self.samples_since_restore += 1
            if self.samples_since_restore > self.RESTORE_GUARD_SAMPLES:
                self.samples_since_restore = None
        before = (self.quality, self.vquality, self.fps)
        if excess < self.DELAY_THRESHOLD_MS:
            self.consecutive_bad = 0
            self.good_samples += 1
            if self.fps < self.max_fps:
                if (self.good_samples >= 2 and self.fps_before_congestion is not None
                        and self.fps_before_congestion > self.fps):
                    self.fps = min(self.max_fps, self.fps_before_congestion)
                    self.fps_before_congestion = None
                    self.samples_since_restore = 0
                    self.good_samples = 0
                elif self.good_samples >= 3:
                    self.fps = min(self.max_fps, self.fps + max(2, self.fps // 5))
                    self.fps_before_congestion = None
                    self.good_samples = 0
            elif ((self.quality < self.base_quality or self.vquality < self.video_quality)
                  and self.good_samples >= 3
                  and (now - self.last_quality_cut) >= self.QUALITY_COOLDOWN_S):
                self.quality = min(self.base_quality, self.quality + 5)
                self.vquality = min(self.video_quality, self.vquality + 5)
                self.good_samples = 0
        else:
            self.good_samples = 0
            self.consecutive_bad += 1
            in_guard = (self.samples_since_restore is not None
                        and self.samples_since_restore <= self.RESTORE_GUARD_SAMPLES)
            failed_restore = in_guard and excess >= self.FAILED_RESTORE_MS
            if in_guard and (failed_restore or self.consecutive_bad >= 3):
                self.fps_before_congestion = max(self.min_fps, self.fps - max(1, self.fps // 4))
                self.samples_since_restore = None
            if not braked:
                if self.consecutive_bad >= 2 or excess >= self.SEVERE_DELAY_MS or failed_restore:
                    if ((self.quality > self.min_quality or self.vquality > self.min_video_quality)
                            and ((now - self.last_quality_cut) >= self.QUALITY_COOLDOWN_S
                                 or excess >= self.SEVERE_DELAY_MS
                                 or failed_restore)):
                        step = 15 if (excess >= 500.0 or failed_restore) else (10 if excess >= 300.0 else 5)
                        self.quality = max(self.min_quality, self.quality - step)
                        self.vquality = max(self.min_video_quality, self.vquality - step)
                        self.last_quality_cut = now
                if excess >= self.SEVERE_DELAY_MS or failed_restore:
                    if self.fps_before_congestion is None:
                        self.fps_before_congestion = self.fps
                    self.fps = max(self.min_fps, self.fps // 2)
                    self.consecutive_bad = 0
                elif (self.consecutive_bad >= 3
                      and (self.quality <= self.min_quality or self.consecutive_bad >= 4)):
                    if self.fps_before_congestion is None:
                        self.fps_before_congestion = self.fps
                    self.fps = max(self.min_fps, self.fps - max(1, self.fps // 5))
                    self.consecutive_bad = 0
        return (self.quality, self.vquality, self.fps) != before

    def check_stall(self, now):
        if not self.in_flight:
            return False
        seq, t0 = min(self.in_flight.items(), key=lambda kv: kv[1])
        elapsed = now - t0
        if elapsed < self.STALL_THRESHOLD_S:
            return False
        ticks = 1 + int((elapsed - self.STALL_THRESHOLD_S) // self.STALL_STEP_S)
        if seq != self.stall_seq:
            self.stall_seq = seq
            self.stall_ticks = 0
        if ticks <= self.stall_ticks:
            return False
        self.stall_ticks = ticks
        self.braked_seqs.add(seq)
        before = (self.quality, self.vquality, self.fps)
        if self.fps_before_congestion is None:
            self.fps_before_congestion = self.fps
        self.fps = max(self.min_fps, self.fps // 2)
        self.quality = max(self.min_quality, self.quality - 10)
        self.vquality = max(self.min_video_quality, self.vquality - 10)
        self.last_quality_cut = now
        self.good_samples = 0
        return (self.quality, self.vquality, self.fps) != before

    def frame_quality(self, is_video=False, force_sharp=False):
        if force_sharp:
            return self.base_quality
        return self.vquality if is_video else self.quality

    def next_interval(self, video_fps=None):
        if video_fps is not None:
            return 1.0 / max(1, min(video_fps, self.fps))
        if self.fps < self.max_fps:
            return 1.0 / max(1, self.fps)
        return 0.0

    def summary(self):
        return 'q=%d/%d fps=%d rtt=%.0fms' % (self.quality, self.vquality, self.fps, self.rtt.get_rtt())
