"""Optional NetworkManager VPN helper for remote NVR access."""

from __future__ import annotations

import logging
import socket
import subprocess
import time

log = logging.getLogger("cctv_lite.vpn")


def tcp_reachable(host: str, port: int, timeout: float = 1.2) -> bool:
    """Return True if a TCP connection to host:port succeeds within timeout."""
    host = (host or "").strip()
    if not host or port <= 0:
        return False
    try:
        with socket.create_connection((host, int(port)), timeout=timeout):
            return True
    except OSError:
        return False


def is_vpn_active(name: str, timeout: float = 5.0) -> bool:
    """Return True if the NetworkManager connection `name` is currently active."""
    name = (name or "").strip()
    if not name:
        return False
    try:
        res = subprocess.run(
            ["nmcli", "-t", "-f", "NAME", "connection", "show", "--active"],
            capture_output=True,
            text=True,
            timeout=timeout,
            check=False,
        )
    except (FileNotFoundError, subprocess.SubprocessError, OSError):
        return False
    if res.returncode != 0:
        return False
    active = {line.strip() for line in res.stdout.splitlines() if line.strip()}
    return name in active


def bring_up_vpn(name: str, timeout: float = 15.0) -> tuple[bool, str]:
    """Start a NetworkManager connection by name."""
    name = (name or "").strip()
    if not name:
        return False, "No VPN name configured"
    try:
        res = subprocess.run(
            ["nmcli", "connection", "up", "id", name],
            capture_output=True,
            text=True,
            timeout=timeout,
            check=False,
        )
    except FileNotFoundError:
        return False, "nmcli not found"
    except subprocess.TimeoutExpired:
        return False, f"Timed out starting VPN '{name}'"
    except OSError as exc:
        return False, str(exc)
    if res.returncode == 0:
        log.info("Started VPN connection '%s'", name)
        return True, (res.stdout or "connected").strip()
    err = (res.stderr or res.stdout or f"exit {res.returncode}").strip()
    log.warning("Failed to start VPN '%s': %s", name, err)
    return False, err


def bring_down_vpn(name: str, timeout: float = 10.0) -> tuple[bool, str]:
    """Stop a NetworkManager connection by name."""
    name = (name or "").strip()
    if not name:
        return True, ""
    try:
        res = subprocess.run(
            ["nmcli", "connection", "down", "id", name],
            capture_output=True,
            text=True,
            timeout=timeout,
            check=False,
        )
    except FileNotFoundError:
        return False, "nmcli not found"
    except subprocess.TimeoutExpired:
        return False, f"Timed out stopping VPN '{name}'"
    except OSError as exc:
        return False, str(exc)
    if res.returncode == 0:
        log.info("Stopped VPN connection '%s'", name)
        return True, (res.stdout or "disconnected").strip()
    err = (res.stderr or res.stdout or f"exit {res.returncode}").strip()
    log.warning("Failed to stop VPN '%s': %s", name, err)
    return False, err


def ensure_nvr_reachable(
    host: str,
    port: int,
    vpn_name: str,
    probe_timeout: float = 1.2,
    post_vpn_wait: float = 6.0,
) -> tuple[bool, bool, str]:
    """Ensure the NVR host:port is reachable, starting `vpn_name` if needed.

    Returns ``(ok, started_vpn, message)``:
    - ``ok``: False only if bringing up the VPN itself failed.
    - ``started_vpn``: True only if this call brought the VPN up (so caller knows
      it owns tearing it down on disconnect/close).
    """
    host = (host or "").strip()
    vpn_name = (vpn_name or "").strip()
    if not vpn_name or not host:
        return True, False, ""

    if tcp_reachable(host, port, timeout=probe_timeout):
        return True, False, "NVR reachable directly"

    if is_vpn_active(vpn_name):
        return True, False, f"VPN '{vpn_name}' already active"

    ok, msg = bring_up_vpn(vpn_name)
    if not ok:
        return False, False, f"Could not start VPN '{vpn_name}': {msg}"

    # Wait briefly for the tunnel handshake and route before launching RTSP streams.
    deadline = time.monotonic() + max(0.0, post_vpn_wait)
    while time.monotonic() < deadline:
        if tcp_reachable(host, port, timeout=1.0):
            return True, True, f"Connected via VPN '{vpn_name}'"
        time.sleep(0.35)

    return True, True, f"VPN '{vpn_name}' started (NVR slow to respond)"
