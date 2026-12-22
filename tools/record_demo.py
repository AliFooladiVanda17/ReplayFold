#!/usr/bin/env python3
"""Record a looping GIF89a demo of docs/index.html from live headless Chrome.

Uses only the Python standard library and numpy (no Pillow, ffmpeg, or OpenCV).
Drives Chrome via the Chrome DevTools Protocol over a pure-stdlib RFC 6455
WebSocket client, decodes PNG screenshots with zlib/struct/numpy, resamples
cleanly with an exact separable box/area filter, builds a shared perceptual
palette (dominant exact UI colors + weighted median-cut), and encodes a
verified looping GIF89a with exact variable-width LZW compression and
per-frame dirty-rect delta encoding.

Example:
    python tools/record_demo.py
    python tools/record_demo.py --dump-frames-dir scratch/frames
"""

from __future__ import annotations

import argparse
import base64
import json
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import urllib.request
import zlib
from pathlib import Path
from typing import Any

import numpy as np

TRANSPARENT_IDX = 255
DEFAULT_HTML = Path(r"D:\ReplayFold\docs\index.html")
DEFAULT_OUT = Path(r"D:\ReplayFold\docs\assets\replayfold-demo.gif")
DEFAULT_CHROME_CANDIDATES = (
    r"C:\Program Files\Google\Chrome\Application\chrome.exe",
    r"C:\Program Files (x86)\Google\Chrome\Application\chrome.exe",
    "google-chrome",
    "chromium",
    "chromium-browser",
)


# ---------------------------------------------------------------------------
# Pure-stdlib CDP WebSocket client
# ---------------------------------------------------------------------------


class CDPClient:
    """Minimal RFC 6455 WebSocket client for Chrome DevTools Protocol."""

    def __init__(self, ws_url: str, timeout: float = 30.0) -> None:
        m = re.match(r"^ws://([^:/]+):(\d+)(/.*)$", ws_url)
        if not m:
            raise ValueError(f"Unsupported WebSocket URL: {ws_url}")
        host, port, path = m.group(1), int(m.group(2)), m.group(3)
        self.sock = socket.create_connection((host, port), timeout=timeout)
        key = base64.b64encode(os.urandom(16)).decode("ascii")
        req = (
            f"GET {path} HTTP/1.1\r\n"
            f"Host: {host}:{port}\r\n"
            f"Upgrade: websocket\r\n"
            f"Connection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {key}\r\n"
            f"Sec-WebSocket-Version: 13\r\n\r\n"
        )
        self.sock.sendall(req.encode("ascii"))
        buf = b""
        while b"\r\n\r\n" not in buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise RuntimeError("WebSocket handshake closed unexpectedly")
            buf += chunk
        hdr, self.buf = buf.split(b"\r\n\r\n", 1)
        status_line = hdr.splitlines()[0]
        if b"101 " not in status_line:
            raise RuntimeError(f"WebSocket upgrade rejected: {status_line!r}")
        self.next_id = 1

    def _recv_exact(self, n: int) -> bytes:
        while len(self.buf) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise RuntimeError("WebSocket EOF while reading frame")
            self.buf += chunk
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def _send_frame(self, opcode: int, payload: bytes) -> None:
        mask = os.urandom(4)
        header = bytearray([0x80 | opcode])
        length = len(payload)
        if length < 126:
            header.append(0x80 | length)
        elif length < 65536:
            header.append(0x80 | 126)
            header.extend(struct.pack("!H", length))
        else:
            header.append(0x80 | 127)
            header.extend(struct.pack("!Q", length))
        header.extend(mask)
        # Fast vectorized masking via numpy
        arr = np.frombuffer(payload, dtype=np.uint8)
        if arr.size:
            mask_arr = np.frombuffer(mask, dtype=np.uint8)
            reps = np.tile(mask_arr, (arr.size + 3) // 4)[: arr.size]
            masked = (arr ^ reps).tobytes()
        else:
            masked = b""
        self.sock.sendall(bytes(header) + masked)

    def _recv_text_message(self) -> str:
        chunks: list[bytes] = []
        while True:
            b0, b1 = self._recv_exact(2)
            fin = (b0 & 0x80) != 0
            opcode = b0 & 0x0F
            masked = (b1 & 0x80) != 0
            length = b1 & 0x7F
            if length == 126:
                length = struct.unpack("!H", self._recv_exact(2))[0]
            elif length == 127:
                length = struct.unpack("!Q", self._recv_exact(8))[0]
            mask = self._recv_exact(4) if masked else None
            data = self._recv_exact(length)
            if mask:
                data = bytes(b ^ mask[i & 3] for i, b in enumerate(data))
            if opcode == 0x9:  # ping -> pong
                self._send_frame(0xA, data)
                continue
            if opcode == 0xA:  # pong
                continue
            if opcode == 0x8:  # close
                raise RuntimeError("WebSocket closed by Chrome")
            if opcode in (0x1, 0x0):
                chunks.append(data)
                if fin:
                    return b"".join(chunks).decode("utf-8")

    def call(self, method: str, params: dict[str, Any] | None = None) -> dict[str, Any]:
        cid = self.next_id
        self.next_id += 1
        msg: dict[str, Any] = {"id": cid, "method": method}
        if params is not None:
            msg["params"] = params
        self._send_frame(0x1, json.dumps(msg).encode("utf-8"))
        while True:
            resp = json.loads(self._recv_text_message())
            if resp.get("id") == cid:
                if "error" in resp:
                    raise RuntimeError(f"CDP error in {method}: {resp['error']}")
                return resp.get("result", {})

    def eval_js(self, expr: str) -> Any:
        res = self.call(
            "Runtime.evaluate",
            {"expression": expr, "returnByValue": True, "awaitPromise": True},
        )
        if "exceptionDetails" in res:
            raise RuntimeError(f"JS exception: {res['exceptionDetails']}")
        return res.get("result", {}).get("value")

    def dispatch_key(self, key: str, code: str, vk: int, text: str = "") -> None:
        base = {
            "key": key,
            "code": code,
            "windowsVirtualKeyCode": vk,
            "nativeVirtualKeyCode": vk,
        }
        down = dict(base, type="keyDown")
        if text:
            down["text"] = text
            down["unmodifiedText"] = text
        self.call("Input.dispatchKeyEvent", down)
        self.call("Input.dispatchKeyEvent", dict(base, type="keyUp"))

    def capture_png_clip(self, x: int, y: int, width: int, height: int) -> bytes:
        res = self.call(
            "Page.captureScreenshot",
            {
                "format": "png",
                "captureBeyondViewport": True,
                "clip": {
                    "x": float(x),
                    "y": float(y),
                    "width": float(width),
                    "height": float(height),
                    "scale": 1.0,
                },
            },
        )
        return base64.b64decode(res["data"])

    def close(self) -> None:
        try:
            self.sock.close()
        except OSError:
            pass


def find_chrome(explicit: str | None) -> str:
    if explicit:
        return explicit
    for cand in DEFAULT_CHROME_CANDIDATES:
        if os.path.sep in cand:
            if os.path.exists(cand):
                return cand
        else:
            found = shutil.which(cand)
            if found:
                return found
    raise FileNotFoundError("Could not find Chrome/Chromium executable; pass --chrome")


# ---------------------------------------------------------------------------
# Pure stdlib + numpy PNG decoder and encoder
# ---------------------------------------------------------------------------


def _paeth(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa = abs(p - a)
    pb = abs(p - b)
    pc = abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def decode_png(data: bytes) -> np.ndarray:
    """Decode an 8-bit non-interlaced PNG to an (H, W, 3) uint8 RGB array."""
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("Invalid PNG signature")
    pos = 8
    ihdr = None
    plte = None
    trns = None
    idat_parts: list[bytes] = []
    while pos < len(data):
        length = struct.unpack(">I", data[pos : pos + 4])[0]
        ctype = data[pos + 4 : pos + 8]
        chunk = data[pos + 8 : pos + 8 + length]
        pos += 12 + length
        if ctype == b"IHDR":
            ihdr = struct.unpack(">IIBBBBB", chunk)
        elif ctype == b"PLTE":
            plte = np.frombuffer(chunk, dtype=np.uint8).reshape(-1, 3)
        elif ctype == b"tRNS":
            trns = np.frombuffer(chunk, dtype=np.uint8)
        elif ctype == b"IDAT":
            idat_parts.append(chunk)
        elif ctype == b"IEND":
            break
    if ihdr is None:
        raise ValueError("PNG missing IHDR chunk")
    width, height, bit_depth, color_type, comp, filt, interlace = ihdr
    if bit_depth != 8 or comp != 0 or filt != 0 or interlace != 0:
        raise ValueError(
            f"Unsupported PNG format: bit_depth={bit_depth}, comp={comp}, "
            f"filt={filt}, interlace={interlace}"
        )
    bpp_map = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}
    if color_type not in bpp_map:
        raise ValueError(f"Unsupported PNG color_type={color_type}")
    bpp = bpp_map[color_type]
    stride = width * bpp
    raw = zlib.decompress(b"".join(idat_parts))
    expected = height * (1 + stride)
    if len(raw) != expected:
        raise ValueError(f"PNG raw size mismatch: got {len(raw)}, expected {expected}")

    out = np.empty((height, stride), dtype=np.uint8)
    prev = bytearray(stride)
    idx = 0
    for y in range(height):
        ftype = raw[idx]
        idx += 1
        row = bytearray(raw[idx : idx + stride])
        idx += stride
        if ftype == 0:
            pass
        elif ftype == 1:  # Sub
            for i in range(bpp, stride):
                row[i] = (row[i] + row[i - bpp]) & 0xFF
        elif ftype == 2:  # Up
            cur_arr = np.frombuffer(row, dtype=np.uint8)
            prev_arr = np.frombuffer(prev, dtype=np.uint8)
            row = bytearray(((cur_arr.astype(np.uint16) + prev_arr) & 0xFF).astype(np.uint8).tobytes())
        elif ftype == 3:  # Average
            for i in range(stride):
                a = row[i - bpp] if i >= bpp else 0
                b = prev[i]
                row[i] = (row[i] + ((a + b) >> 1)) & 0xFF
        elif ftype == 4:  # Paeth
            for i in range(stride):
                a = row[i - bpp] if i >= bpp else 0
                b = prev[i]
                c = prev[i - bpp] if i >= bpp else 0
                row[i] = (row[i] + _paeth(a, b, c)) & 0xFF
        else:
            raise ValueError(f"Unknown PNG filter type {ftype}")
        out[y] = np.frombuffer(row, dtype=np.uint8)
        prev = row

    img = out.reshape(height, width, bpp)
    if color_type == 2:  # RGB
        return img.copy()
    if color_type == 6:  # RGBA -> composite onto white
        rgb = img[:, :, :3].astype(np.float32)
        alpha = img[:, :, 3:4].astype(np.float32) / 255.0
        comp_rgb = rgb * alpha + 255.0 * (1.0 - alpha)
        return np.clip(np.rint(comp_rgb), 0, 255).astype(np.uint8)
    if color_type == 0:  # Grayscale
        return np.repeat(img, 3, axis=2)
    if color_type == 4:  # Grayscale + Alpha
        gray = img[:, :, :1].astype(np.float32)
        alpha = img[:, :, 1:2].astype(np.float32) / 255.0
        comp_g = gray * alpha + 255.0 * (1.0 - alpha)
        return np.repeat(np.clip(np.rint(comp_g), 0, 255).astype(np.uint8), 3, axis=2)
    # color_type == 3: indexed
    if plte is None:
        raise ValueError("Indexed PNG missing PLTE chunk")
    indices = img[:, :, 0]
    rgb = plte[indices]
    if trns is not None and trns.size > 0:
        alpha_lut = np.full(len(plte), 255, dtype=np.uint8)
        alpha_lut[: trns.size] = trns
        alpha = alpha_lut[indices][:, :, None].astype(np.float32) / 255.0
        rgb = np.clip(np.rint(rgb.astype(np.float32) * alpha + 255.0 * (1.0 - alpha)), 0, 255).astype(np.uint8)
    return rgb


def _png_chunk(ctype: bytes, data: bytes) -> bytes:
    crc = zlib.crc32(ctype + data) & 0xFFFFFFFF
    return struct.pack(">I", len(data)) + ctype + data + struct.pack(">I", crc)


def encode_png(rgb: np.ndarray) -> bytes:
    """Encode an (H, W, 3) uint8 RGB array as a valid PNG (for inspection dumps)."""
    h, w, c = rgb.shape
    if c != 3 or rgb.dtype != np.uint8:
        raise ValueError("encode_png expects (H, W, 3) uint8 array")
    rows = np.concatenate(
        [np.zeros((h, 1), dtype=np.uint8), rgb.reshape(h, w * 3)],
        axis=1,
    )
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    idat = zlib.compress(rows.tobytes(), level=6)
    return (
        b"\x89PNG\r\n\x1a\n"
        + _png_chunk(b"IHDR", ihdr)
        + _png_chunk(b"IDAT", idat)
        + _png_chunk(b"IEND", b"")
    )


# ---------------------------------------------------------------------------
# Exact separable box/area-filter downsampling
# ---------------------------------------------------------------------------


def _area_weights(src_n: int, dst_n: int) -> np.ndarray:
    """Return a (dst_n, src_n) float64 exact pixel-area coverage matrix."""
    weights = np.zeros((dst_n, src_n), dtype=np.float64)
    scale = src_n / dst_n
    for j in range(dst_n):
        s0 = j * scale
        s1 = (j + 1) * scale
        i0 = int(np.floor(s0))
        i1 = int(np.ceil(s1))
        total = 0.0
        for i in range(max(0, i0), min(src_n, i1)):
            ov = min(s1, i + 1.0) - max(s0, float(i))
            if ov > 0.0:
                weights[j, i] = ov
                total += ov
        if total > 0.0:
            weights[j] /= total
    return weights


def resize_area(rgb: np.ndarray, dst_w: int, dst_h: int) -> np.ndarray:
    """Downsample/resample (H, W, 3) uint8 RGB image using exact area averaging."""
    src_h, src_w, _ = rgb.shape
    if src_h == dst_h and src_w == dst_w:
        return rgb.copy()
    wy = _area_weights(src_h, dst_h)
    wx = _area_weights(src_w, dst_w)
    f = rgb.astype(np.float64)
    # Apply vertical then horizontal linear transform per channel
    horiz = np.einsum("ij,jkw->ikw", wy, f)
    res = np.einsum("ikw,lk->ilw", horiz, wx)
    return np.clip(np.rint(res), 0, 255).astype(np.uint8)


# ---------------------------------------------------------------------------
# Shared palette builder (exact dominant UI colors + weighted median-cut)
# ---------------------------------------------------------------------------


def _pack_rgb(rgb: np.ndarray) -> np.ndarray:
    return (
        (rgb[..., 0].astype(np.uint32) << 16)
        | (rgb[..., 1].astype(np.uint32) << 8)
        | rgb[..., 2].astype(np.uint32)
    )


def _unpack_rgb(packed: np.ndarray) -> np.ndarray:
    return np.stack(
        [
            ((packed >> 16) & 0xFF).astype(np.uint8),
            ((packed >> 8) & 0xFF).astype(np.uint8),
            (packed & 0xFF).astype(np.uint8),
        ],
        axis=-1,
    )


def build_shared_palette(
    frames: list[np.ndarray],
    max_colors: int = 255,
    exact_lock_count: int = 64,
) -> np.ndarray:
    """Build a crisp 256-entry RGB palette (slot 255 reserved for transparency).

    Locks the top frequent exact UI colors so flat backgrounds, borders, and
    body text retain zero tint, then fills remaining slots using weighted
    median-cut (`count ** 0.55`) so vivid status badges and strokes keep
    dedicated palette slots.
    """
    packed_all = np.concatenate([_pack_rgb(fr).ravel() for fr in frames])
    uniq, counts = np.unique(packed_all, return_counts=True)
    order = np.argsort(-counts)
    uniq = uniq[order]
    counts = counts[order]

    palette = np.zeros((256, 3), dtype=np.uint8)
    if uniq.size <= max_colors:
        colors = _unpack_rgb(uniq)
        palette[: colors.shape[0]] = colors
        return palette

    lock_n = min(exact_lock_count, max_colors // 3, uniq.size)
    locked = _unpack_rgb(uniq[:lock_n])
    rem_colors = _unpack_rgb(uniq[lock_n:]).astype(np.float64)
    rem_counts = counts[lock_n:].astype(np.float64)
    rem_weights = np.power(rem_counts, 0.55)
    target_boxes = max_colors - lock_n

    # Each box is (priority, color_indices_array)
    boxes: list[np.ndarray] = [np.arange(rem_colors.shape[0], dtype=np.int32)]

    def box_score(idxs: np.ndarray) -> tuple[float, int]:
        if idxs.size <= 1:
            return (0.0, 0)
        pts = rem_colors[idxs]
        ranges = pts.max(axis=0) - pts.min(axis=0)
        ch = int(np.argmax(ranges))
        # Perceptual channel range weight (R, G, B)
        ch_w = (2.0, 4.0, 3.0)
        spread = float(ranges[ch] * (ch_w[ch] ** 0.5))
        weight_sum = float(rem_weights[idxs].sum())
        return (spread * (weight_sum ** 0.65), ch)

    scores = [box_score(boxes[0])]
    while len(boxes) < target_boxes:
        best_i = max(range(len(boxes)), key=lambda i: scores[i][0])
        best_score, ch = scores[best_i]
        if best_score <= 0.0:
            break
        idxs = boxes[best_i]
        vals = rem_colors[idxs, ch]
        ord_i = np.argsort(vals, kind="mergesort")
        idxs = idxs[ord_i]
        w = rem_weights[idxs]
        half = float(w.sum()) * 0.5
        csum = np.cumsum(w)
        split = int(np.searchsorted(csum, half))
        split = max(1, min(idxs.size - 1, split))
        left, right = idxs[:split], idxs[split:]
        boxes[best_i] = left
        scores[best_i] = box_score(left)
        boxes.append(right)
        scores.append(box_score(right))

    mc_colors = []
    for idxs in boxes:
        c_pts = rem_colors[idxs]
        c_cnt = rem_counts[idxs][:, None]
        mean = (c_pts * c_cnt).sum(axis=0) / c_cnt.sum()
        mc_colors.append(np.clip(np.rint(mean), 0, 255).astype(np.uint8))

    combined = np.vstack([locked, np.array(mc_colors, dtype=np.uint8)])
    palette[: combined.shape[0]] = combined[:max_colors]
    return palette


def quantize_frames(
    frames: list[np.ndarray],
    palette: np.ndarray,
    opaque_count: int = 255,
) -> list[np.ndarray]:
    """Map RGB frames to nearest opaque palette indices via unique-color LUT."""
    packed_all = np.concatenate([_pack_rgb(fr).ravel() for fr in frames])
    uniq = np.unique(packed_all)
    uniq_rgb = _unpack_rgb(uniq).astype(np.float32)
    pal_rgb = palette[:opaque_count].astype(np.float32)
    weights = np.array([2.0, 4.0, 3.0], dtype=np.float32)

    nearest = np.empty(uniq.size, dtype=np.uint8)
    chunk = 1024
    for s in range(0, uniq.size, chunk):
        e = min(uniq.size, s + chunk)
        diff = uniq_rgb[s:e, None, :] - pal_rgb[None, :, :]
        dist2 = (diff * diff * weights).sum(axis=2)
        nearest[s:e] = np.argmin(dist2, axis=1).astype(np.uint8)

    # uniq is already sorted by np.unique, so searchsorted is exact and fast.
    out: list[np.ndarray] = []
    for fr in frames:
        p = _pack_rgb(fr)
        pos = np.searchsorted(uniq, p)
        out.append(nearest[pos].astype(np.uint8))
    return out


# ---------------------------------------------------------------------------
# Exact GIF89a LZW encoder + strict round-trip decoder/verifier
# ---------------------------------------------------------------------------


def _pack_subblocks(data: bytes) -> bytes:
    out = bytearray()
    for i in range(0, len(data), 255):
        part = data[i : i + 255]
        out.append(len(part))
        out.extend(part)
    out.append(0)
    return bytes(out)


def lzw_encode_gif(pixels: bytes, min_code_size: int = 8) -> bytes:
    """Encode pixel indices using exact GIF89a LSB-first variable-width LZW."""
    clear_code = 1 << min_code_size
    eoi_code = clear_code + 1
    code_size = min_code_size + 1
    next_code = eoi_code + 1
    max_table = 4096

    bit_buf = 0
    bit_count = 0
    out = bytearray()

    def emit(code: int, width: int) -> None:
        nonlocal bit_buf, bit_count
        bit_buf |= code << bit_count
        bit_count += width
        while bit_count >= 8:
            out.append(bit_buf & 0xFF)
            bit_buf >>= 8
            bit_count -= 8

    emit(clear_code, code_size)
    if not pixels:
        emit(eoi_code, code_size)
        if bit_count > 0:
            out.append(bit_buf & 0xFF)
        return bytes([min_code_size]) + _pack_subblocks(bytes(out))

    table: dict[int, int] = {}
    prefix = pixels[0]
    for b in pixels[1:]:
        # Pack (prefix, b) into one integer key (prefix < 4096, b < 256)
        key = (prefix << 8) | b
        existing = table.get(key)
        if existing is not None:
            prefix = existing
        else:
            emit(prefix, code_size)
            if next_code < max_table:
                table[key] = next_code
                next_code += 1
                if next_code > (1 << code_size) and code_size < 12:
                    code_size += 1
            else:
                emit(clear_code, code_size)
                table.clear()
                code_size = min_code_size + 1
                next_code = eoi_code + 1
            prefix = b

    emit(prefix, code_size)
    emit(eoi_code, code_size)
    if bit_count > 0:
        out.append(bit_buf & 0xFF)
    return bytes([min_code_size]) + _pack_subblocks(bytes(out))


def lzw_decode_gif(min_code_size: int, compressed: bytes, expected_len: int) -> bytes:
    """Strict GIF89a LSB-first variable-width LZW decoder for verification."""
    clear_code = 1 << min_code_size
    eoi_code = clear_code + 1
    code_size = min_code_size + 1
    next_code = eoi_code + 1

    # Base dictionary: single-byte entries 0..clear_code-1
    table: list[bytes] = [bytes([i]) for i in range(clear_code)] + [b"", b""]
    bit_buf = 0
    bit_count = 0
    pos = 0
    data_len = len(compressed)

    def read_code() -> int:
        nonlocal bit_buf, bit_count, pos
        while bit_count < code_size:
            if pos >= data_len:
                raise ValueError("Truncated LZW bitstream")
            bit_buf |= compressed[pos] << bit_count
            bit_count += 8
            pos += 1
        code = bit_buf & ((1 << code_size) - 1)
        bit_buf >>= code_size
        bit_count -= code_size
        return code

    out = bytearray()
    prev_entry: bytes | None = None
    saw_eoi = False
    while True:
        code = read_code()
        if code == clear_code:
            code_size = min_code_size + 1
            next_code = eoi_code + 1
            table = table[: eoi_code + 1]
            prev_entry = None
            continue
        if code == eoi_code:
            saw_eoi = True
            break
        if code < len(table):
            entry = table[code]
        elif code == len(table) and prev_entry is not None:
            entry = prev_entry + prev_entry[:1]
        else:
            raise ValueError(f"Invalid LZW code {code} (table size {len(table)})")
        out.extend(entry)
        if prev_entry is not None and next_code < 4096:
            table.append(prev_entry + entry[:1])
            next_code += 1
            if next_code == (1 << code_size) and code_size < 12:
                code_size += 1
        prev_entry = entry

    if not saw_eoi:
        raise ValueError("LZW stream missing EOI code")
    if len(out) != expected_len:
        raise ValueError(f"LZW decoded {len(out)} pixels, expected {expected_len}")
    return bytes(out)


def encode_gif89a(
    indexed_frames: list[np.ndarray],
    delays_cs: list[int],
    palette: np.ndarray,
) -> tuple[bytes, list[np.ndarray], list[int]]:
    """Encode looping GIF89a with dirty-rect delta encoding (keeps smaller choice)."""
    if len(indexed_frames) != len(delays_cs) or not indexed_frames:
        raise ValueError("Need at least one frame and matching delays")
    height, width = indexed_frames[0].shape

    # Merge strictly identical consecutive frames into combined dwell time
    merged_frames: list[np.ndarray] = [indexed_frames[0]]
    merged_delays: list[int] = [delays_cs[0]]
    for fr, dl in zip(indexed_frames[1:], delays_cs[1:]):
        if np.array_equal(fr, merged_frames[-1]):
            merged_delays[-1] += dl
        else:
            merged_frames.append(fr)
            merged_delays.append(dl)

    buf = bytearray()
    buf.extend(b"GIF89a")
    # Logical Screen Descriptor: GCT flag=1, color res=7, sort=0, size=7 (256 colors)
    buf.extend(struct.pack("<HHBBB", width, height, 0xF7, 0, 0))
    buf.extend(palette[:256].astype(np.uint8).tobytes())
    # Netscape 2.0 infinite loop extension (loop count = 0)
    buf.extend(b"\x21\xff\x0bNETSCAPE2.0\x03\x01\x00\x00\x00")

    prev: np.ndarray | None = None
    for fr, delay_cs in zip(merged_frames, merged_delays):
        if prev is None:
            left, top, sub_w, sub_h = 0, 0, width, height
            gce_packed = 0x04  # disposal=1 (do not dispose), no transparency
            lzw_block = lzw_encode_gif(fr.tobytes(), 8)
            trans_idx = 0
        else:
            diff = fr != prev
            ys, xs = np.nonzero(diff)
            top, bottom = int(ys.min()), int(ys.max()) + 1
            left, right = int(xs.min()), int(xs.max()) + 1
            sub_w = right - left
            sub_h = bottom - top
            crop_opaque = fr[top:bottom, left:right]
            crop_diff = diff[top:bottom, left:right]
            crop_trans = np.where(crop_diff, crop_opaque, np.uint8(TRANSPARENT_IDX))
            lzw_opaque = lzw_encode_gif(crop_opaque.tobytes(), 8)
            lzw_trans = lzw_encode_gif(crop_trans.tobytes(), 8)
            if len(lzw_trans) <= len(lzw_opaque):
                gce_packed = 0x05  # disposal=1 + transparent color flag
                trans_idx = TRANSPARENT_IDX
                lzw_block = lzw_trans
            else:
                gce_packed = 0x04
                trans_idx = 0
                lzw_block = lzw_opaque

        # Graphic Control Extension
        buf.extend(b"\x21\xf9\x04")
        buf.extend(struct.pack("<BHB", gce_packed, delay_cs, trans_idx))
        buf.append(0x00)
        # Image Descriptor (no local color table, not interlaced)
        buf.extend(struct.pack("<BHHHHB", 0x2C, left, top, sub_w, sub_h, 0x00))
        buf.extend(lzw_block)
        prev = fr

    buf.append(0x3B)  # GIF trailer
    return bytes(buf), merged_frames, merged_delays


def verify_gif89a(
    data: bytes,
    expected_frames: list[np.ndarray],
    expected_delays_cs: list[int],
) -> dict[str, Any]:
    """Strictly parse GIF89a, validate extensions, and round-trip verify every pixel."""
    if data[:6] != b"GIF89a":
        raise AssertionError(f"Bad GIF magic: {data[:6]!r}")
    width, height, packed, _bg, _pa = struct.unpack("<HHBBB", data[6:13])
    gct_flag = (packed & 0x80) != 0
    gct_size = 2 << (packed & 0x07)
    pos = 13
    if not gct_flag or gct_size != 256:
        raise AssertionError(f"Unexpected GCT config: flag={gct_flag}, size={gct_size}")
    pos += gct_size * 3

    def read_subblocks(p: int) -> tuple[bytes, int]:
        out = bytearray()
        while True:
            if p >= len(data):
                raise AssertionError("Truncated sub-block length")
            n = data[p]
            p += 1
            if n == 0:
                return bytes(out), p
            if p + n > len(data):
                raise AssertionError("Truncated sub-block payload")
            out.extend(data[p : p + n])
            p += n

    has_netscape_loop = False
    loop_count = None
    gce: tuple[int, int, int, int] | None = None
    canvas = np.zeros((height, width), dtype=np.uint8)
    decoded_frames: list[np.ndarray] = []
    decoded_delays: list[int] = []

    while pos < len(data):
        intro = data[pos]
        pos += 1
        if intro == 0x3B:  # Trailer
            if pos != len(data):
                raise AssertionError(f"Trailing bytes after GIF trailer: {len(data) - pos}")
            break
        if intro == 0x21:  # Extension
            if pos >= len(data):
                raise AssertionError("Truncated extension label")
            label = data[pos]
            pos += 1
            if label == 0xF9:  # GCE
                if data[pos] != 4:
                    raise AssertionError(f"Bad GCE block size {data[pos]}")
                gp, delay, tidx = struct.unpack("<BHB", data[pos + 1 : pos + 5])
                if data[pos + 5] != 0:
                    raise AssertionError("Missing GCE terminator")
                pos += 6
                gce = ((gp >> 2) & 0x07, gp & 0x01, delay, tidx)
            elif label == 0xFF:  # Application Extension
                app_len = data[pos]
                app_id = data[pos + 1 : pos + 1 + app_len]
                pos += 1 + app_len
                payload, pos = read_subblocks(pos)
                if app_id == b"NETSCAPE2.0" and len(payload) == 3 and payload[0] == 1:
                    has_netscape_loop = True
                    loop_count = struct.unpack("<H", payload[1:3])[0]
            else:
                _, pos = read_subblocks(pos)
            continue
        if intro == 0x2C:  # Image Descriptor
            left, top, sw, sh, ipacked = struct.unpack("<HHHHB", data[pos : pos + 9])
            pos += 9
            if ipacked & 0x80:
                lct_size = 2 << (ipacked & 0x07)
                pos += lct_size * 3
            if pos >= len(data):
                raise AssertionError("Missing LZW min_code_size")
            min_code_size = data[pos]
            pos += 1
            compressed, pos = read_subblocks(pos)
            raw_px = lzw_decode_gif(min_code_size, compressed, sw * sh)
            patch = np.frombuffer(raw_px, dtype=np.uint8).reshape(sh, sw)
            disposal, trans_flag, delay, tidx = gce if gce else (0, 0, 0, 0)
            if trans_flag:
                mask = patch != tidx
                sub = canvas[top : top + sh, left : left + sw]
                sub[mask] = patch[mask]
            else:
                canvas[top : top + sh, left : left + sw] = patch
            if disposal == 2:
                raise AssertionError("Unexpected disposal=2 in verifier")
            decoded_frames.append(canvas.copy())
            decoded_delays.append(delay)
            gce = None
            continue
        raise AssertionError(f"Unknown GIF block introducer 0x{intro:02x} at {pos - 1}")
    else:
        raise AssertionError("GIF missing 0x3B trailer")

    if not has_netscape_loop or loop_count != 0:
        raise AssertionError(f"NETSCAPE2.0 infinite loop missing: present={has_netscape_loop}, count={loop_count}")
    if len(decoded_frames) != len(expected_frames):
        raise AssertionError(f"Frame count mismatch: {len(decoded_frames)} vs {len(expected_frames)}")
    for i, (dec, exp) in enumerate(zip(decoded_frames, expected_frames)):
        if not np.array_equal(dec, exp):
            raise AssertionError(f"Pixel mismatch in decoded frame {i}")
    if decoded_delays != expected_delays_cs:
        raise AssertionError(f"Delay mismatch: {decoded_delays} vs {expected_delays_cs}")

    return {
        "width": width,
        "height": height,
        "frames": len(decoded_frames),
        "loop_count": loop_count,
        "duration_s": round(sum(decoded_delays) / 100.0, 2),
        "bytes": len(data),
        "delays_cs": decoded_delays,
        "pixel_roundtrip_exact": True,
    }


# ---------------------------------------------------------------------------
# Storyboard recording on live docs/index.html
# ---------------------------------------------------------------------------


def _scroll_and_wait(cdp: CDPClient, y: int) -> None:
    cdp.eval_js(f"window.scrollTo({{top: {int(y)}, left: 0, behavior: 'instant'}})")
    cdp.eval_js(
        "new Promise(r => requestAnimationFrame(() => requestAnimationFrame(r)))"
    )
    time.sleep(0.08)


def _active_event_label(cdp: CDPClient) -> str:
    return str(
        cdp.eval_js(
            "(() => {"
            "  const m = document.querySelector('.scrubber-label-row')?.innerText || '';"
            "  return m.replace(/\\s+/g, ' ').trim();"
            "})()"
        )
    )


def _assert_contains(actual: str, needle: str, step: str) -> None:
    if needle not in actual:
        raise AssertionError(f"[{step}] expected {needle!r} in {actual!r}")


def record_storyboard(
    html_path: Path,
    chrome_path: str,
    viewport_w: int,
    viewport_h: int,
    capture_h: int,
) -> list[tuple[str, bytes, int]]:
    """Drive docs/index.html in live headless Chrome and return (name, png_bytes, delay_cs)."""
    html_url = html_path.resolve().as_uri()
    captures: list[tuple[str, bytes, int]] = []

    with tempfile.TemporaryDirectory(prefix="replayfold_cdp_") as user_data_dir:
        proc = subprocess.Popen(
            [
                chrome_path,
                "--headless=new",
                "--disable-gpu",
                "--remote-debugging-port=0",
                f"--user-data-dir={user_data_dir}",
                f"--window-size={viewport_w},{viewport_h}",
                "--disable-extensions",
                "--no-first-run",
                "--no-default-browser-check",
                "about:blank",
            ],
            stderr=subprocess.PIPE,
            stdout=subprocess.DEVNULL,
            text=True,
        )
        try:
            port = None
            t0 = time.time()
            while time.time() - t0 < 20:
                line = proc.stderr.readline() if proc.stderr else ""
                if not line:
                    time.sleep(0.05)
                    continue
                m = re.search(r"ws://127\.0\.0\.1:(\d+)/", line)
                if m:
                    port = int(m.group(1))
                    break
            if port is None:
                raise RuntimeError("Chrome did not expose DevTools debugging port in time")

            pages = json.loads(
                urllib.request.urlopen(f"http://127.0.0.1:{port}/json/list", timeout=10).read()
            )
            page = next(p for p in pages if p.get("type") == "page")
            cdp = CDPClient(page["webSocketDebuggerUrl"])
            try:
                cdp.call(
                    "Emulation.setDeviceMetricsOverride",
                    {
                        "width": viewport_w,
                        "height": viewport_h,
                        "deviceScaleFactor": 1,
                        "mobile": False,
                    },
                )
                cdp.call("Page.enable")
                cdp.call("Page.navigate", {"url": html_url})
                ready = False
                for _ in range(100):
                    val = cdp.eval_js(
                        "document.readyState === 'complete' && "
                        "!!document.querySelector('[role=tablist]') && "
                        "!!document.querySelector('.compare-grid')"
                    )
                    if val:
                        ready = True
                        break
                    time.sleep(0.1)
                if not ready:
                    raise RuntimeError("Timed out waiting for docs/index.html to render")
                time.sleep(0.25)

                # Measure section anchors dynamically for clean framing
                def rect_top(sel: str) -> int:
                    return int(
                        cdp.eval_js(
                            f"Math.round(document.querySelector({json.dumps(sel)})"
                            ".getBoundingClientRect().top + window.scrollY)"
                        )
                    )

                def capture(name: str, y: int, delay_cs: int) -> None:
                    _scroll_and_wait(cdp, y)
                    png = cdp.capture_png_clip(0, y, viewport_w, capture_h)
                    captures.append((name, png, delay_cs))
                    print(f"  captured {name}: y={y} h={capture_h} delay={delay_cs/100:.1f}s ({len(png)} B png)")

                # 1a. Case B hero banner + nav + scrubber (event_id 426)
                lbl = _active_event_label(cdp)
                _assert_contains(lbl, "event_id 426", "case_b_initial")
                capture("01_case_b_hero_426", 0, 180)

                # 1b. Case B conflict schematic + scrubber (event_id 426: A/12 + B/21 vs Fixed DENIED)
                schem_y = max(0, rect_top('[aria-label="Timeline scrubber and playback controls"]') - 6)
                capture("02_case_b_conflict_426", schem_y, 240)

                # 2. Case B stale release (event_id 341) via real 'd' key
                cdp.eval_js("document.body.focus()")
                cdp.dispatch_key("d", "KeyD", 68, "d")
                time.sleep(0.12)
                _assert_contains(_active_event_label(cdp), "event_id 341", "case_b_div_341")
                capture("03_case_b_stale_release_341", schem_y, 240)

                # 3. Case B step back via real ArrowLeft key: 256 -> 170 -> 85
                for expected_eid, fname in (
                    ("256", "04_case_b_step_256"),
                    ("170", "05_case_b_step_170"),
                    ("85", "06_case_b_step_85"),
                ):
                    cdp.dispatch_key("ArrowLeft", "ArrowLeft", 37)
                    time.sleep(0.1)
                    _assert_contains(_active_event_label(cdp), f"event_id {expected_eid}", fname)
                    capture(fname, schem_y, 70)

                # 4. Case B Final Single-Deletion Checks panel — click #2 (event_id 170) to show Selected
                cdp.eval_js(
                    "document.querySelector('.deletion-card button[data-explain-eid=\"170\"]').click()"
                )
                time.sleep(0.12)
                sel_text = cdp.eval_js(
                    "document.querySelector('.deletion-card button[data-explain-eid=\"170\"]')?.innerText"
                )
                _assert_contains(str(sel_text), "Selected", "deletion_select_170")
                del_y = max(
                    0,
                    int(
                        cdp.eval_js(
                            "Math.round(document.querySelector('.deletion-list').closest('section')"
                            ".getBoundingClientRect().top + window.scrollY)"
                        )
                    )
                    - 8,
                )
                capture("07_case_b_deletion_checks", del_y, 220)

                # 5. Case B Original 512 view (showing 512 -> 5 reduction toggle)
                cdp.eval_js(
                    "(() => {"
                    "  const btns = Array.from(document.querySelectorAll('.view-toggle button'));"
                    "  const orig = btns.find(b => /Original/i.test(b.innerText));"
                    "  if (!orig) throw new Error('Original view button not found');"
                    "  orig.click();"
                    "})()"
                )
                time.sleep(0.2)
                orig_pressed = cdp.eval_js(
                    "Array.from(document.querySelectorAll('.view-toggle button'))"
                    ".find(b => /Original/i.test(b.innerText))?.getAttribute('aria-pressed')"
                )
                _assert_contains(str(orig_pressed), "true", "original_512_toggle")
                capture("08_case_b_original_512", 0, 140)

                # 6a. Switch to Case A via ArrowRight on focused tablist
                cdp.eval_js("document.querySelectorAll('[role=tab]')[0].focus()")
                cdp.dispatch_key("ArrowRight", "ArrowRight", 39)
                time.sleep(0.2)
                # Ensure Reduced (4) view is active after switching tabs
                red_pressed = cdp.eval_js(
                    "Array.from(document.querySelectorAll('.view-toggle button'))"
                    ".find(b => /Reduced/i.test(b.innerText))?.getAttribute('aria-pressed')"
                )
                if red_pressed != "true":
                    cdp.eval_js(
                        "Array.from(document.querySelectorAll('.view-toggle button'))"
                        ".find(b => /Reduced/i.test(b.innerText)).click()"
                    )
                    time.sleep(0.15)
                active_tab = str(
                    cdp.eval_js("document.querySelector('[role=tab][aria-selected=\"true\"]')?.innerText || ''")
                )
                _assert_contains(active_tab, "Case A", "switch_case_a")
                _assert_contains(_active_event_label(cdp), "event_id 496", "case_a_496")
                # Remove tab focus ring before schematic framing by focusing body
                cdp.eval_js("document.activeElement && document.activeElement.blur && document.activeElement.blur()")
                capture("09_case_a_hero_496", 0, 130)

                # 6b. Case A conflict schematic (event_id 496: pos 2 double move vs pos 1 fixed)
                schem_y_a = max(0, rect_top('[aria-label="Timeline scrubber and playback controls"]') - 6)
                capture("10_case_a_conflict_496", schem_y_a, 240)

                # 7. Case A divergence (event_id 341) via real 'd' key
                cdp.dispatch_key("d", "KeyD", 68, "d")
                time.sleep(0.12)
                _assert_contains(_active_event_label(cdp), "event_id 341", "case_a_div_341")
                capture("11_case_a_divergence_341", schem_y_a, 240)

                # 8. Case A step back via real ArrowLeft key: 168 (SAVE) -> 37 (STEP 42)
                for expected_eid, fname in (
                    ("168", "12_case_a_step_168"),
                    ("37", "13_case_a_step_37"),
                ):
                    cdp.dispatch_key("ArrowLeft", "ArrowLeft", 37)
                    time.sleep(0.1)
                    _assert_contains(_active_event_label(cdp), f"event_id {expected_eid}", fname)
                    capture(fname, schem_y_a, 80)

                return captures
            finally:
                cdp.close()
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()


def main() -> int:
    parser = argparse.ArgumentParser(description="Record ReplayFold looping GIF89a demo from headless Chrome.")
    parser.add_argument("--html", type=Path, default=DEFAULT_HTML, help="Path to docs/index.html")
    parser.add_argument("--out", type=Path, default=DEFAULT_OUT, help="Output GIF89a path")
    parser.add_argument("--chrome", type=str, default=None, help="Explicit Chrome/Chromium executable path")
    parser.add_argument("--viewport-width", type=int, default=1280, help="Chrome viewport width")
    parser.add_argument("--viewport-height", type=int, default=800, help="Chrome viewport height")
    parser.add_argument("--capture-height", type=int, default=1024, help="Document clip height in CSS px")
    parser.add_argument("--target-width", type=int, default=960, help="Output GIF width in pixels")
    parser.add_argument("--palette-colors", type=int, default=255, help="Opaque shared palette size (max 255)")
    parser.add_argument("--dump-frames-dir", type=Path, default=None, help="Optional dir to dump quantized PNGs")
    args = parser.parse_args()

    if not args.html.is_file():
        raise FileNotFoundError(f"HTML file not found: {args.html}")
    if not (16 <= args.palette_colors <= 255):
        raise ValueError("--palette-colors must be between 16 and 255")

    chrome_path = find_chrome(args.chrome)
    target_h = int(round(args.capture_height * (args.target_width / args.viewport_width)))

    print(f"Recording live headless Chrome ({args.viewport_width}x{args.viewport_height}, clip h={args.capture_height}) -> {args.target_width}x{target_h}")
    raw_captures = record_storyboard(
        html_path=args.html,
        chrome_path=chrome_path,
        viewport_w=args.viewport_width,
        viewport_h=args.viewport_height,
        capture_h=args.capture_height,
    )

    print("Decoding and area-resampling PNG frames...")
    resized_frames: list[np.ndarray] = []
    names: list[str] = []
    delays: list[int] = []
    for name, png_bytes, delay_cs in raw_captures:
        rgb = decode_png(png_bytes)
        small = resize_area(rgb, args.target_width, target_h)
        resized_frames.append(small)
        names.append(name)
        delays.append(delay_cs)

    print(f"Building shared {args.palette_colors}-color palette (+1 transparent slot)...")
    palette = build_shared_palette(resized_frames, max_colors=args.palette_colors)
    indexed_frames = quantize_frames(resized_frames, palette, opaque_count=args.palette_colors)

    if args.dump_frames_dir is not None:
        args.dump_frames_dir.mkdir(parents=True, exist_ok=True)
        for name, idx_fr in zip(names, indexed_frames):
            rgb_q = palette[idx_fr]
            out_png = args.dump_frames_dir / f"{name}.png"
            out_png.write_bytes(encode_png(rgb_q))
        print(f"Dumped {len(indexed_frames)} quantized inspection PNGs to {args.dump_frames_dir}")

    print("Encoding GIF89a with dirty-rect delta optimization and exact LZW...")
    gif_bytes, merged_frames, merged_delays = encode_gif89a(indexed_frames, delays, palette)

    print("Verifying GIF89a binary structure and full pixel round-trip decode...")
    stats = verify_gif89a(gif_bytes, merged_frames, merged_delays)

    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(gif_bytes)

    size_kib = stats["bytes"] / 1024.0
    size_mib = stats["bytes"] / (1024.0 * 1024.0)
    print(
        f"SUCCESS: {args.out}\n"
        f"  dimensions: {stats['width']}x{stats['height']}\n"
        f"  frames:     {stats['frames']}\n"
        f"  duration:   {stats['duration_s']:.2f}s (loop_count={stats['loop_count']})\n"
        f"  size:       {stats['bytes']:,} bytes ({size_kib:.1f} KiB / {size_mib:.3f} MiB)\n"
        f"  roundtrip:  {'EXACT' if stats['pixel_roundtrip_exact'] else 'FAILED'}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
