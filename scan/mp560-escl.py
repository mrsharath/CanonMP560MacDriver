#!/usr/bin/env python3
"""eSCL (AirScan) bridge for the Canon PIXMA MP560 scanner.

macOS Image Capture, Preview and Printers & Scanners talk to network
scanners over eSCL: a small HTTP + XML protocol, found through Bonjour as
`_uscan._tcp`. The MP560 predates eSCL and only speaks Canon's own scanner
protocol (over USB or BJNP on Wi-Fi), which SANE's `pixma` backend
implements. This server sits in between: it advertises an eSCL scanner on
this Mac and runs each scan with SANE's `scanimage`.

Only the Python standard library is used, so it runs on the Python that
ships with the Xcode command line tools.
"""

import argparse
import os
import re
import signal
import subprocess
import sys
import tempfile
import threading
import time
import uuid
import xml.etree.ElementTree as ET
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from xml.sax.saxutils import escape

SCAN_NS = "http://schemas.hp.com/imaging/escl/2011/05/03"
PWG_NS = "http://www.pwg.org/schemas/2010/12/sm"

MAKE_MODEL = "Canon PIXMA MP560"
RESOLUTIONS = (75, 150, 300, 600)
FORMATS = {  # eSCL MIME type -> scanimage --format
    "image/jpeg": "jpeg",
    "application/pdf": "pdf",
    "image/png": "png",
}
COLOR_MODES = {"RGB24": "Color", "Grayscale8": "Gray"}
# Platen size in eSCL units (1/300 inch). SANE reports 216.069 x 297.011 mm.
MAX_W, MAX_H = 2551, 3507

log_lock = threading.Lock()


def log(*parts):
    with log_lock:
        print(time.strftime("%H:%M:%S"), *parts, file=sys.stderr, flush=True)


def local_name(tag):
    return tag.rsplit("}", 1)[-1]


# --------------------------------------------------------------- SANE side


class Scanner:
    """Finds the MP560 through SANE and runs one scan at a time."""

    def __init__(self, scanimage, sane_config, device=None):
        self.scanimage = scanimage
        self.env = dict(os.environ)
        if sane_config:
            self.env["SANE_CONFIG_DIR"] = sane_config
        self.device = device
        self.fixed_device = device is not None
        self.busy = threading.Lock()

    def find_device(self):
        env = dict(self.env)
        env.setdefault("SANE_DEBUG_BJNP", "2")
        try:
            r = subprocess.run(
                [self.scanimage, "-f", "%d%n"],
                env=env, capture_output=True, text=True, timeout=60,
            )
        except (OSError, subprocess.SubprocessError) as e:
            log("scanner lookup failed:", e)
            return None
        out = r.stdout
        devices = [d.strip() for d in out.splitlines() if "MP560" in d]
        # Prefer USB (faster, names look like pixma:04A9173E_...) over BJNP.
        devices.sort(key=lambda d: 0 if "04A9173E" in d.upper() else 1)
        if devices:
            log("using scanner", devices[0])
            return devices[0]
        detail = [l for l in r.stderr.splitlines() if "ERROR" in l or "rror" in l or "not found" in l]
        log("no MP560 found by SANE;", " | ".join(detail[-6:]) or r.stderr.strip()[-400:])
        return None

    def current_device(self, refresh=False):
        if self.fixed_device:
            return self.device
        if refresh or not self.device:
            self.device = self.find_device()
        return self.device

    def command(self, device, settings, fmt):
        mm = lambda v: "%.2f" % (v * 25.4 / 300.0)
        return [
            self.scanimage, "-d", device,
            "--resolution", str(settings["resolution"]),
            "--mode", COLOR_MODES[settings["color"]],
            "-l", mm(settings["x"]), "-t", mm(settings["y"]),
            "-x", mm(settings["w"]), "-y", mm(settings["h"]),
            "--format", FORMATS[fmt],
        ]


# -------------------------------------------------------------- scan jobs


class Job:
    def __init__(self, settings, fmt):
        self.id = str(uuid.uuid4())
        self.settings = settings
        self.format = fmt
        self.created = time.time()
        self.state = "Processing"  # Processing, Completed, Canceled, Aborted
        self.reason = "JobScanning"
        self.delivered = False
        self.proc = None
        self.done = threading.Event()
        fd, self.path = tempfile.mkstemp(prefix="mp560-scan-", suffix="." + FORMATS[fmt])
        os.close(fd)

    def cleanup(self):
        try:
            os.unlink(self.path)
        except OSError:
            pass


class Jobs:
    def __init__(self, scanner):
        self.scanner = scanner
        self.jobs = {}
        self.lock = threading.Lock()

    def start(self, settings, fmt):
        if not self.scanner.busy.acquire(blocking=False):
            return None
        job = Job(settings, fmt)
        with self.lock:
            self.jobs[job.id] = job
            self._expire()
        threading.Thread(target=self._run, args=(job,), daemon=True).start()
        return job

    def _run(self, job):
        try:
            for attempt in range(3):
                # Look the scanner up again on retries: BJNP discovery over
                # Wi-Fi sometimes misses the printer on the first try.
                device = self.scanner.current_device(refresh=attempt > 0)
                if not device:
                    continue
                cmd = self.scanner.command(device, job.settings, job.format)
                log("scan", job.id[:8], " ".join(cmd[1:]))
                with open(job.path, "wb") as out:
                    job.proc = subprocess.Popen(
                        cmd, stdout=out, stderr=subprocess.PIPE, env=self.scanner.env,
                    )
                    _, err = job.proc.communicate()
                if job.state == "Canceled":
                    return
                if job.proc.returncode == 0:
                    job.state, job.reason = "Completed", "JobCompletedSuccessfully"
                    log("scan", job.id[:8], "done,", os.path.getsize(job.path), "bytes")
                    return
                log("scan", job.id[:8], "failed:", err.decode(errors="replace").strip()[-300:])
                if os.path.getsize(job.path) > 0 or self.scanner.fixed_device:
                    break  # failed part way through: don't rescan
            job.state, job.reason = "Aborted", "AbortedBySystem"
        finally:
            job.done.set()
            self.scanner.busy.release()

    def get(self, job_id):
        with self.lock:
            return self.jobs.get(job_id)

    def cancel(self, job):
        if job.state == "Processing":
            job.state, job.reason = "Canceled", "JobCanceledByUser"
            if job.proc and job.proc.poll() is None:
                job.proc.send_signal(signal.SIGINT)
                try:
                    job.proc.wait(10)
                except subprocess.TimeoutExpired:
                    job.proc.kill()

    def all(self):
        with self.lock:
            return list(self.jobs.values())

    def _expire(self):
        # Keep a short history for ScannerStatus; drop files after 10 minutes.
        now = time.time()
        for jid, job in list(self.jobs.items()):
            if job.done.is_set() and now - job.created > 600:
                job.cleanup()
                del self.jobs[jid]


# ------------------------------------------------------------- eSCL bits


def capabilities_xml(uuid_str, admin_uri):
    res = "".join(
        "<scan:DiscreteResolution><scan:XResolution>%d</scan:XResolution>"
        "<scan:YResolution>%d</scan:YResolution></scan:DiscreteResolution>" % (r, r)
        for r in RESOLUTIONS
    )
    fmts = "".join("<pwg:DocumentFormat>%s</pwg:DocumentFormat>" % f for f in FORMATS)
    fmts += "".join("<scan:DocumentFormatExt>%s</scan:DocumentFormatExt>" % f for f in FORMATS)
    modes = "".join("<scan:ColorMode>%s</scan:ColorMode>" % m for m in COLOR_MODES)
    intents = "".join(
        "<scan:Intent>%s</scan:Intent>" % i
        for i in ("Document", "TextAndGraphic", "Photo", "Preview")
    )
    return f"""<?xml version="1.0" encoding="UTF-8"?>
<scan:ScannerCapabilities xmlns:scan="{SCAN_NS}" xmlns:pwg="{PWG_NS}">
<pwg:Version>2.63</pwg:Version>
<pwg:MakeAndModel>{MAKE_MODEL}</pwg:MakeAndModel>
<pwg:SerialNumber>{uuid_str[-12:]}</pwg:SerialNumber>
<scan:UUID>{uuid_str}</scan:UUID>
<scan:AdminURI>{escape(admin_uri)}</scan:AdminURI>
<scan:Platen><scan:PlatenInputCaps>
<scan:MinWidth>16</scan:MinWidth><scan:MaxWidth>{MAX_W}</scan:MaxWidth>
<scan:MinHeight>16</scan:MinHeight><scan:MaxHeight>{MAX_H}</scan:MaxHeight>
<scan:MaxScanRegions>1</scan:MaxScanRegions>
<scan:SettingProfiles><scan:SettingProfile>
<scan:ColorModes>{modes}</scan:ColorModes>
<scan:DocumentFormats>{fmts}</scan:DocumentFormats>
<scan:SupportedResolutions><scan:DiscreteResolutions>{res}</scan:DiscreteResolutions></scan:SupportedResolutions>
<scan:ColorSpaces><scan:ColorSpace>sRGB</scan:ColorSpace></scan:ColorSpaces>
</scan:SettingProfile></scan:SettingProfiles>
<scan:SupportedIntents>{intents}</scan:SupportedIntents>
<scan:MaxOpticalXResolution>{RESOLUTIONS[-1]}</scan:MaxOpticalXResolution>
<scan:MaxOpticalYResolution>{RESOLUTIONS[-1]}</scan:MaxOpticalYResolution>
<scan:RiskyLeftMargin>0</scan:RiskyLeftMargin><scan:RiskyRightMargin>0</scan:RiskyRightMargin>
<scan:RiskyTopMargin>0</scan:RiskyTopMargin><scan:RiskyBottomMargin>0</scan:RiskyBottomMargin>
</scan:PlatenInputCaps></scan:Platen>
</scan:ScannerCapabilities>
"""


def status_xml(jobs, busy):
    parts = []
    for job in sorted(jobs, key=lambda j: j.created, reverse=True):
        done = 1 if job.state == "Completed" else 0
        parts.append(
            "<scan:JobInfo>"
            f"<pwg:JobUri>/eSCL/ScanJobs/{job.id}</pwg:JobUri>"
            f"<pwg:JobUuid>{job.id}</pwg:JobUuid>"
            f"<scan:Age>{int(time.time() - job.created)}</scan:Age>"
            f"<pwg:ImagesCompleted>{done}</pwg:ImagesCompleted>"
            f"<pwg:ImagesToTransfer>{0 if job.delivered else 1}</pwg:ImagesToTransfer>"
            f"<pwg:JobState>{job.state}</pwg:JobState>"
            f"<pwg:JobStateReasons><pwg:JobStateReason>{job.reason}</pwg:JobStateReason></pwg:JobStateReasons>"
            "</scan:JobInfo>"
        )
    state = "Processing" if busy else "Idle"
    return f"""<?xml version="1.0" encoding="UTF-8"?>
<scan:ScannerStatus xmlns:scan="{SCAN_NS}" xmlns:pwg="{PWG_NS}">
<pwg:Version>2.63</pwg:Version>
<pwg:State>{state}</pwg:State>
<scan:Jobs>{''.join(parts)}</scan:Jobs>
</scan:ScannerStatus>
"""


def parse_settings(body):
    """Read an eSCL ScanSettings document into the few values we need."""
    root = ET.fromstring(body)
    values = {}
    region = {}
    for el in root.iter():
        name = local_name(el.tag)
        text = (el.text or "").strip()
        if name in ("XResolution", "ColorMode", "DocumentFormat",
                    "DocumentFormatExt", "InputSource", "Intent"):
            values.setdefault(name, text)
        elif name in ("Width", "Height", "XOffset", "YOffset"):
            region.setdefault(name, int(float(text)))

    want = int(values.get("XResolution", 300))
    resolution = min(RESOLUTIONS, key=lambda r: (abs(r - want), r))
    color = values.get("ColorMode", "RGB24")
    if color not in COLOR_MODES:
        color = "Grayscale8" if "gray" in color.lower() or "black" in color.lower() else "RGB24"
    fmt = values.get("DocumentFormatExt") or values.get("DocumentFormat") or "image/jpeg"
    if fmt not in FORMATS:
        fmt = "image/jpeg"

    x = max(0, min(region.get("XOffset", 0), MAX_W - 16))
    y = max(0, min(region.get("YOffset", 0), MAX_H - 16))
    w = max(16, min(region.get("Width", MAX_W), MAX_W - x))
    h = max(16, min(region.get("Height", MAX_H), MAX_H - y))
    return {"resolution": resolution, "color": color, "x": x, "y": y, "w": w, "h": h}, fmt


# ------------------------------------------------------------ HTTP server


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "MP560-eSCL/1.0"

    def log_message(self, fmt, *args):
        if self.server.verbose:
            log(self.address_string(), fmt % args)

    def send_body(self, code, body=b"", ctype="text/xml", headers=()):
        if isinstance(body, str):
            body = body.encode()
        self.send_response(code)
        if body:
            self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        for k, v in headers:
            self.send_header(k, v)
        self.end_headers()
        if body and self.command != "HEAD":
            self.wfile.write(body)

    def path_parts(self):
        return [p for p in self.path.split("?")[0].split("/") if p]

    def do_HEAD(self):
        self.do_GET()

    def do_GET(self):
        parts = self.path_parts()
        srv = self.server
        if parts == ["eSCL", "ScannerCapabilities"]:
            host = self.headers.get("Host") or "localhost:%d" % srv.server_port
            self.send_body(200, capabilities_xml(srv.uuid, "http://%s/" % host))
        elif parts == ["eSCL", "ScannerStatus"]:
            self.send_body(200, status_xml(srv.jobs.all(), srv.scanner.busy.locked()))
        elif len(parts) == 4 and parts[:2] == ["eSCL", "ScanJobs"] and parts[3] == "NextDocument":
            self.next_document(parts[2])
        elif len(parts) == 4 and parts[:2] == ["eSCL", "ScanJobs"] and parts[3] == "ScanImageInfo":
            self.send_body(404)
        elif parts == []:
            self.send_body(200, "<html><body><h1>%s</h1><p>eSCL scanner bridge. "
                           "Use Image Capture or Preview to scan.</p></body></html>" % MAKE_MODEL,
                           "text/html")
        else:
            self.send_body(404)

    def do_POST(self):
        parts = self.path_parts()
        if parts != ["eSCL", "ScanJobs"]:
            self.send_body(404)
            return
        length = int(self.headers.get("Content-Length") or 0)
        body = self.rfile.read(length)
        try:
            settings, fmt = parse_settings(body)
        except (ET.ParseError, ValueError) as e:
            log("bad ScanSettings:", e)
            self.send_body(400)
            return
        job = self.server.jobs.start(settings, fmt)
        if job is None:
            self.send_body(503, headers=[("Retry-After", "10")])
            return
        log("job", job.id[:8], fmt, settings)
        host = self.headers.get("Host") or "localhost:%d" % self.server.server_port
        self.send_body(201, headers=[("Location", "http://%s/eSCL/ScanJobs/%s" % (host, job.id))])

    def do_DELETE(self):
        parts = self.path_parts()
        job = self.server.jobs.get(parts[2]) if len(parts) == 3 and parts[:2] == ["eSCL", "ScanJobs"] else None
        if not job:
            self.send_body(404)
            return
        log("job", job.id[:8], "cancel requested")
        self.server.jobs.cancel(job)
        self.send_body(200)

    def next_document(self, job_id):
        job = self.server.jobs.get(job_id)
        if not job or job.delivered or job.state in ("Canceled",):
            self.send_body(404)
            return
        # Wait for the first bytes (or the end of the scan) before answering,
        # so a scan that fails straight away is reported as an error.
        with open(job.path, "rb") as f:
            while not job.done.is_set() and os.path.getsize(job.path) == 0:
                job.done.wait(0.2)
            if job.state in ("Aborted", "Canceled") and os.path.getsize(job.path) == 0:
                self.send_body(503 if job.state == "Aborted" else 404)
                return
            job.delivered = True
            self.send_response(200)
            self.send_header("Content-Type", job.format)
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            try:
                # Stream the file as scanimage writes it.
                while True:
                    chunk = f.read(65536)
                    if chunk:
                        self.wfile.write(b"%x\r\n%s\r\n" % (len(chunk), chunk))
                        continue
                    if job.done.is_set():
                        rest = f.read()
                        if not rest:
                            break
                        self.wfile.write(b"%x\r\n%s\r\n" % (len(rest), rest))
                        continue
                    job.done.wait(0.1)
                if job.state == "Completed":
                    self.wfile.write(b"0\r\n\r\n")
                else:
                    self.close_connection = True  # truncated: drop the connection
            except (BrokenPipeError, ConnectionResetError):
                log("job", job.id[:8], "client went away")
                self.server.jobs.cancel(job)
                self.close_connection = True


class Server(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True


def advertise(name, port, uuid_str, local_only, interface=None):
    """Register the scanner with Bonjour through macOS's dns-sd tool."""
    txt = [
        "txtvers=1",
        "ty=" + MAKE_MODEL,
        "note=Canon MP560 via this Mac",
        "rs=eSCL",
        "vers=2.63",
        "pdl=" + ",".join(FORMATS),
        "cs=color,grayscale",
        "is=platen",
        "duplex=F",
        "UUID=" + uuid_str,
        "adminurl=http://localhost:%d/" % port,
    ]
    cmd = ["/usr/bin/dns-sd"]
    if local_only:
        cmd.append("-lo")
    cmd += ["-R", name, "_uscan._tcp", "local", str(port)] + txt
    return subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def stable_uuid(state_dir):
    path = os.path.join(state_dir, "uuid")
    try:
        with open(path) as f:
            return str(uuid.UUID(f.read().strip()))
    except (OSError, ValueError):
        u = str(uuid.uuid4())
        try:
            os.makedirs(state_dir, exist_ok=True)
            with open(path, "w") as f:
                f.write(u + "\n")
        except OSError:
            pass
        return u


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    support = os.path.expanduser("~/Library/Application Support/MP560Scan")
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("--port", type=int, default=8560)
    p.add_argument("--name", default="Canon MP560")
    p.add_argument("--listen", default="0.0.0.0",
                   help="address to listen on (default all, so the Bonjour address works)")
    p.add_argument("--share", action="store_true",
                   help="advertise on the network, not only to this Mac")
    p.add_argument("--device", help="SANE device name (default: find the MP560)")
    p.add_argument("--scanimage", default=None)
    p.add_argument("--sane-config", default=None,
                   help="SANE config directory (default: next to this script)")
    p.add_argument("--no-bonjour", action="store_true")
    p.add_argument("-v", "--verbose", action="store_true")
    args = p.parse_args()

    scanimage = args.scanimage
    if not scanimage:
        for c in ("/opt/homebrew/bin/scanimage", "/usr/local/bin/scanimage"):
            if os.access(c, os.X_OK):
                scanimage = c
                break
        else:
            sys.exit("scanimage not found: install SANE with `brew install sane-backends`")
    sane_config = args.sane_config
    if not sane_config:
        for c in (os.path.join(support, "sane.d"), os.path.join(here, "sane.d")):
            if os.path.isdir(c):
                sane_config = c
                break

    scanner = Scanner(scanimage, sane_config, args.device)
    server = Server((args.listen, args.port), Handler)
    server.verbose = args.verbose
    server.scanner = scanner
    server.jobs = Jobs(scanner)
    server.uuid = stable_uuid(support)

    threading.Thread(target=scanner.current_device, daemon=True).start()
    bonjour = None
    if not args.no_bonjour:
        bonjour = advertise(args.name, args.port, server.uuid, not args.share)

    def stop(*_):
        if bonjour:
            bonjour.terminate()
        for job in server.jobs.all():
            server.jobs.cancel(job)
            job.cleanup()
        os._exit(0)

    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)
    log("eSCL bridge for %s on port %d (%s)" % (
        MAKE_MODEL, args.port, "shared on the network" if args.share else "this Mac only"))
    server.serve_forever()


if __name__ == "__main__":
    main()
