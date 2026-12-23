"""Unit tests for manual Connect / Disconnect and optional Auto-VPN behavior."""

from __future__ import annotations

import sys
from pathlib import Path
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from cctv_lite.app import CctvWindow, Gdk
from cctv_lite import vpn


class ConnectionState(unittest.TestCase):
    def _mock_window(self, connected: bool = False, vpn_name: str = ""):
        w = SimpleNamespace(
            config=SimpleNamespace(
                data={
                    "host": "192.0.2.10",
                    "port": 554,
                    "vpn_connection": vpn_name,
                    "vpn_disconnect_on_close": True,
                },
                ui=lambda: {"pause_when_unmapped": True},
                rtsp=lambda: {"stagger_ms": 0},
                active_layout=lambda: SimpleNamespace(
                    name="All 4×4 (sub)", quality="sub", cameras=["cam01"]
                ),
                camera_map=lambda: {"cam01": SimpleNamespace(id="cam01", enabled=True)},
                needs_setup=lambda: False,
            ),
            _connected=connected,
            _connecting=False,
            _connect_epoch=0,
            _vpn_started_by_us=None,
            _connect_error=None,
            _names_synced_once=False,
            _background_suspended=False,
            _layout_epoch=0,
            _detail_epoch=0,
            _fullscreen_cam=None,
            _detail_took_fullscreen=False,
            _pending_release=[],
            _settings_win=None,
            players={},
            cells={},
            _detail_player=None,
            _grid=None,
            header=Mock(),
            grid_host=Mock(),
            single_picture_box=Mock(),
            get_mapped=lambda: True,
            is_fullscreen=lambda: False,
            unfullscreen=Mock(),
            _clear_start_timers=Mock(),
            _update_connection_ui=Mock(),
            build_layout=Mock(),
            _auto_sync_names=Mock(),
            _empty_box=Mock(),
            _on_unmap=Mock(),
            _on_map=Mock(),
            _when_released=Mock(),
            teardown_players=Mock(),
            _stop_managed_vpn=Mock(),
        )
        w._begin_connected_streams = lambda: CctvWindow._begin_connected_streams(w)
        return w

    def test_disconnected_blocks_stream_starts(self):
        w = self._mock_window(connected=False)
        CctvWindow._on_map(w)
        CctvWindow._start_players_staggered(w)
        CctvWindow._start_players_staggered_hard(w)
        CctvWindow.reconnect_all(w)
        CctvWindow._toggle_pause_all(w)
        CctvWindow.build_layout(w)
        w._update_connection_ui.assert_called_once()

    def test_surface_state_while_disconnected_never_starts_or_stops(self):
        w = self._mock_window(connected=False)
        surface = SimpleNamespace(get_state=lambda: Gdk.ToplevelState.SUSPENDED)
        CctvWindow._on_surface_state(w, surface)
        self.assertTrue(w._background_suspended)
        w._on_unmap.assert_not_called()
        surface.get_state = lambda: 0
        CctvWindow._on_surface_state(w, surface)
        self.assertFalse(w._background_suspended)
        w._on_map.assert_not_called()

    def test_connect_streams_builds_layout_and_syncs_names_once(self):
        w = self._mock_window(connected=False)
        with patch("cctv_lite.app.GLib.timeout_add_seconds") as mock_timeout:
            CctvWindow.connect_streams(w)
            self.assertTrue(w._connected)
            w._update_connection_ui.assert_called_once()
            w.build_layout.assert_called_once()
            mock_timeout.assert_called_once_with(3, w._auto_sync_names)

            # Second connect is a no-op
            CctvWindow.connect_streams(w)
            w.build_layout.assert_called_once()

    def test_disconnect_streams_releases_players_and_stops_managed_vpn(self):
        w = self._mock_window(connected=True, vpn_name="my-vpn")
        p1, p2, detail = Mock(), Mock(), Mock()
        w.players = {"cam01": p1, "cam02": p2}
        w.cells = {"cam01": Mock(), "cam02": Mock()}
        w._detail_player = detail
        w._fullscreen_cam = "cam01"
        w._detail_took_fullscreen = True
        w.is_fullscreen = lambda: True

        callbacks = []

        def fake_when_released(players, then, timeout_ms=1500):
            callbacks.append((list(players), then))

        w._when_released = fake_when_released

        CctvWindow.disconnect_streams(w)
        self.assertFalse(w._connected)
        self.assertEqual(w.players, {})
        self.assertEqual(w.cells, {})
        self.assertIsNone(w._detail_player)
        self.assertIsNone(w._fullscreen_cam)
        w.header.set_visible.assert_called_once_with(True)
        w.unfullscreen.assert_called_once()
        w._update_connection_ui.assert_called_once()
        self.assertEqual(len(callbacks), 1)
        released, cleanup = callbacks[0]
        self.assertEqual(released, [p1, p2, detail])
        self.assertEqual(w._pending_release, [p1, p2, detail])

        # Once released while still disconnected, boxes are cleared and managed VPN stops
        cleanup()
        self.assertEqual(w._pending_release, [])
        self.assertEqual(w._empty_box.call_count, 2)
        w._stop_managed_vpn.assert_called_once_with(blocking=False)

    def test_toggle_connection_switches_state(self):
        w = self._mock_window(connected=False)
        w.connect_streams = Mock()
        w.disconnect_streams = Mock()

        CctvWindow.toggle_connection(w)
        w.connect_streams.assert_called_once()
        w.disconnect_streams.assert_not_called()

        w._connected = True
        CctvWindow.toggle_connection(w)
        w.disconnect_streams.assert_called_once()

    def test_cancel_while_connecting_resets_state(self):
        w = self._mock_window(connected=False, vpn_name="my-vpn")
        w._connecting = True
        CctvWindow.disconnect_streams(w)
        self.assertFalse(w._connecting)
        self.assertFalse(w._connected)
        self.assertEqual(w._connect_epoch, 1)
        w._update_connection_ui.assert_called_once()

    def test_destroy_all_stops_managed_vpn_blocking(self):
        w = self._mock_window(connected=True, vpn_name="my-vpn")
        CctvWindow.destroy_all(w)
        w.teardown_players.assert_called_once()
        w._stop_managed_vpn.assert_called_once_with(blocking=True)

    def test_stop_managed_vpn_only_runs_once_and_respects_config(self):
        w = self._mock_window(connected=False, vpn_name="my-vpn")
        w._vpn_started_by_us = "my-vpn"
        with patch("cctv_lite.app.bring_down_vpn") as mock_down:
            CctvWindow._stop_managed_vpn(w, blocking=True)
            mock_down.assert_called_once_with("my-vpn", timeout=5.0)
            # Second call is a no-op because _vpn_started_by_us was cleared
            CctvWindow._stop_managed_vpn(w, blocking=True)
            mock_down.assert_called_once()

        w._vpn_started_by_us = "my-vpn"
        w.config.data["vpn_disconnect_on_close"] = False
        with patch("cctv_lite.app.bring_down_vpn") as mock_down:
            CctvWindow._stop_managed_vpn(w, blocking=True)
            mock_down.assert_not_called()

    def test_quality_change_while_disconnected_only_updates_ui(self):
        w = self._mock_window(connected=False)
        CctvWindow._apply_quality(w, "main")
        w._update_connection_ui.assert_called_once()


class VpnHelper(unittest.TestCase):
    def test_direct_reachability_skips_vpn(self):
        with (
            patch("cctv_lite.vpn.tcp_reachable", return_value=True),
            patch("cctv_lite.vpn.bring_up_vpn") as mock_up,
        ):
            ok, started, _msg = vpn.ensure_nvr_reachable("192.0.2.10", 554, "my-vpn")
            self.assertTrue(ok)
            self.assertFalse(started)
            mock_up.assert_not_called()

    def test_already_active_vpn_not_claimed(self):
        with (
            patch("cctv_lite.vpn.tcp_reachable", return_value=False),
            patch("cctv_lite.vpn.is_vpn_active", return_value=True),
            patch("cctv_lite.vpn.bring_up_vpn") as mock_up,
        ):
            ok, started, _msg = vpn.ensure_nvr_reachable("192.0.2.10", 554, "my-vpn")
            self.assertTrue(ok)
            self.assertFalse(started)
            mock_up.assert_not_called()

    def test_starts_vpn_when_unreachable_and_inactive(self):
        with (
            patch("cctv_lite.vpn.tcp_reachable", side_effect=[False, True]),
            patch("cctv_lite.vpn.is_vpn_active", return_value=False),
            patch("cctv_lite.vpn.bring_up_vpn", return_value=(True, "ok")) as mock_up,
        ):
            ok, started, msg = vpn.ensure_nvr_reachable(
                "192.0.2.10", 554, "my-vpn", post_vpn_wait=2.0
            )
            self.assertTrue(ok)
            self.assertTrue(started)
            self.assertIn("my-vpn", msg)
            mock_up.assert_called_once_with("my-vpn")

    def test_returns_error_when_vpn_start_fails(self):
        with (
            patch("cctv_lite.vpn.tcp_reachable", return_value=False),
            patch("cctv_lite.vpn.is_vpn_active", return_value=False),
            patch("cctv_lite.vpn.bring_up_vpn", return_value=(False, "not found")),
        ):
            ok, started, msg = vpn.ensure_nvr_reachable("192.0.2.10", 554, "my-vpn")
            self.assertFalse(ok)
            self.assertFalse(started)
            self.assertIn("not found", msg)


if __name__ == "__main__":
    unittest.main()
