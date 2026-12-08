import asyncio
import subprocess
import sys
import threading
import time
import numpy as np
import cv2
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from playwright.async_api import async_playwright

TARGET_W, TARGET_H = 256, 64
FRAME_BYTES = TARGET_W * TARGET_H          # 1 byte/pixel, gray
PORT = 8000

# ---------------- 1. Capture the HLS URL ----------------
async def capture_stream_url(page_url):
    async with async_playwright() as p:
        browser = await p.chromium.launch(headless=True)
        page = await browser.new_page()
        captured = []
        page.on("response", lambda r: captured.append(r.url) if ".m3u8" in r.url else None)
        try:
            await page.goto(page_url, wait_until="domcontentloaded", timeout=60000)
            await page.wait_for_selector("video", timeout=30000)
            await page.wait_for_timeout(8000)
        finally:
            await browser.close()
        return captured[0] if captured else None

# ---------------- 2.  dither ----------------
BAYER8 = np.array([
    [ 0,32, 8,40, 2,34,10,42],
    [48,16,56,24,50,18,58,26],
    [12,44, 4,36,14,46, 6,38],
    [60,28,52,20,62,30,54,22],
    [ 3,35,11,43, 1,33, 9,41],
    [51,19,59,27,49,17,57,25],
    [15,47, 7,39,13,45, 5,37],
    [63,31,55,23,61,29,53,21],
], dtype=np.int16)

def bayer_dither(img_gray):
    h, w = img_gray.shape
    # tile the 8x8 matrix to the image size, scale 0..63 -> 0..252
    thresh = np.tile(BAYER8, (h // 8, w // 8)) * 4
    return ((img_gray.astype(np.int16) > thresh) * 255).astype(np.uint8)

# ---------------- 3. Shared latest-frame store ----------------
class FrameStore:
    def __init__(self):
        self.data = None
        self.gen = 0
        self.cond = threading.Condition()
    def put(self, data):
        with self.cond:
            self.data = data
            self.gen += 1
            self.cond.notify_all()
    def wait_next(self, last_gen, timeout=1.0):
        with self.cond:
            if self.gen == last_gen:
                self.cond.wait(timeout)
            return self.gen, self.data

frames = FrameStore()
stop = threading.Event()

# ---------------- 4. FFmpeg reader thread ----------------
def reader_thread(hls_url):
    vf = (
        f"scale={TARGET_W}:{TARGET_H}:force_original_aspect_ratio=increase,"
        f"crop={TARGET_W}:{TARGET_H}:0:25"
    )
    cmd = [
        "ffmpeg",
        "-loglevel", "error",
        "-fflags", "nobuffer+discardcorrupt",
        "-flags", "low_delay",
        "-analyzeduration", "1000000",
        "-probesize", "1000000",
        "-reconnect", "1",
        "-reconnect_streamed", "1",
        "-reconnect_delay_max", "5",
        "-re", 
        "-i", hls_url,
        "-an", "-sn",
        "-vf", vf,
        "-pix_fmt", "gray",
        "-f", "rawvideo", "-",
    ]
    proc = subprocess.Popen(
        cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, bufsize=10**8
    )

    def pump_stderr():
        for line in iter(proc.stderr.readline, b""):
            s = line.decode(errors="replace").rstrip()
            if s and "Cannot reuse HTTP connection" not in s:
                print(f"[ffmpeg] {s}")

    threading.Thread(target=pump_stderr, daemon=True).start()

    try:
        while not stop.is_set():
            raw = proc.stdout.read(FRAME_BYTES)
            if len(raw) != FRAME_BYTES:
                print("[ffmpeg] stream ended (short read)")
                break
            canvas = np.frombuffer(raw, dtype=np.uint8).reshape((TARGET_H, TARGET_W))
            dithered = bayer_dither(canvas)
            ok, buf = cv2.imencode(".png", dithered)
            if ok:
                frames.put(buf.tobytes())
    finally:
        proc.stdout.close()
        proc.kill()
        proc.wait()

# ---------------- 5. HTTP server ----------------
HTML = b"""<!doctype html>
<html><head><title>ESP32 preview</title></head>
<body style="margin:0;background:#111;display:flex;align-items:center;justify-content:center;height:100vh;">
  <img src="/stream" style="width:1024px;height:256px;image-rendering:pixelated;border:1px solid #333;">
</body></html>"""

class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass  # silence per-request access logs

    def do_GET(self):
        if self.path == "/":
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.end_headers()
            self.wfile.write(HTML)
        elif self.path == "/raw":
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.end_headers()
            last = -1
            try:
                while not stop.is_set():
                    gen, png_data = frames.wait_next(last, timeout=1.0)
                    if gen == last or png_data is None:
                        continue
                    last = gen
                    # decode the PNG we already have back to a dithered canvas
                    arr = cv2.imdecode(np.frombuffer(png_data, np.uint8), cv2.IMREAD_GRAYSCALE)
                    raw = pack_ssd1306(arr)
                    self.wfile.write(raw)          # exactly 2048 bytes
            except (BrokenPipeError, ConnectionResetError):
                pass
        elif self.path == "/stream":
            self.send_response(200)
            self.send_header("Content-Type", "multipart/x-mixed-replace; boundary=frame")
            self.end_headers()
            last = -1
            try:
                while not stop.is_set():
                    gen, data = frames.wait_next(last, timeout=1.0)
                    if gen == last or data is None:
                        continue
                    last = gen
                    self.wfile.write(b"--frame\r\n")
                    self.wfile.write(b"Content-Type: image/png\r\n\r\n")
                    self.wfile.write(data)
                    self.wfile.write(b"\r\n")
            except (BrokenPipeError, ConnectionResetError):
                pass  # browser navigated away
        else:
            self.send_response(404)
            self.end_headers()

def pack_ssd1306(frame_256x64):
    """frame_256x64: uint8 array, 0 or 255. Returns 2048 bytes (left then right)."""
    left  = bytearray(1024)
    right = bytearray(1024)
    h, w = frame_256x64.shape  # (64, 256)
    for page in range(8):          # 8 pages of 8 rows
        for x in range(128):       # left half columns 0..127
            byte = 0
            for bit in range(8):
                y = page * 8 + bit
                if frame_256x64[y, x] > 128:
                    byte |= (1 << bit)   # LSB = top row of page
            left[page * 128 + x] = byte
        for x in range(128):       # right half columns 128..255
            byte = 0
            for bit in range(8):
                y = page * 8 + bit
                if frame_256x64[y, x + 128] > 128:
                    byte |= (1 << bit)
            right[page * 128 + x] = byte
    return bytes(left) + bytes(right)

# ---------------- 6. Entry point ----------------
if __name__ == "__main__":
    if len(sys.argv) > 1 and ".m3u8" in sys.argv[1]:
        hls_url = sys.argv[1]
    else:
        page_url = sys.argv[1] if len(sys.argv) > 1 else \
            "https://rutube.ru/video/786ff687eb699ff366f61842491e4817/"
        print(f"[main] extracting HLS from {page_url}")
        hls_url = asyncio.run(capture_stream_url(page_url))

    if not hls_url:
        sys.exit("[main] failed to capture an .m3u8 URL")

    print(f"[main] stream: {hls_url[:100]}...")

    threading.Thread(target=reader_thread, args=(hls_url,), daemon=True).start()

    server = ThreadingHTTPServer(("0.0.0.0", PORT), Handler)
    print(f"[main] open http://localhost:{PORT} in your browser")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        stop.set()
        server.shutdown()
        print("\n[main] bye")


