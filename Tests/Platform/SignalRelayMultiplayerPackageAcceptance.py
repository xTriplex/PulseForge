#!/usr/bin/env python3
"""Export Signal Relay Players and exercise late join and round reset on the headless host."""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time

from RuntimeUIPackageAcceptance import (
    configure_linux_xvfb_environment,
    digest_tree,
    find_lavapipe_manifest,
    run,
    start_linux_xvfb,
    stop_linux_xvfb,
    verify_linux_xvfb_display,
)
from StandalonePackageDesktopSmoke import _build_environment, _make_read_only


def _verify_headless_server_runtime(server_executable: Path) -> int:
    """Reject a dedicated-server binary that pulls in presentation or device backends."""
    ldd = shutil.which("ldd")
    if not ldd:
        raise RuntimeError("Linux dedicated-server acceptance requires ldd to inspect the runtime library closure")
    try:
        result = subprocess.run([ldd, str(server_executable.resolve(strict=True))], check=False, text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=10)
    except (OSError, subprocess.TimeoutExpired) as error:
        raise RuntimeError(f"could not inspect dedicated-server shared-library dependencies: {error}") from error
    if result.returncode != 0:
        raise RuntimeError(f"ldd failed for the dedicated server ({result.returncode}):\n{result.stdout}")
    if "not found" in result.stdout:
        raise RuntimeError(f"dedicated server has an unresolved shared-library dependency:\n{result.stdout}")

    forbidden = re.compile(
        r"^lib(vulkan|GL|OpenGL|GLX|EGL|GLESv|gbm|drm|X11|Xext|Xrender|Xrandr|Xcursor|Xi|Xfixes|"
        r"Xinerama|Xss|Xxf86vm|xcb|wayland-client|wayland-egl|xkbcommon|decor|asound|pulse|pipewire|"
        r"jack|portaudio|sndio|openal|soundio|ao)[^ \t]*\.so",
        re.IGNORECASE,
    )
    dependencies = []
    for line in result.stdout.splitlines():
        name = line.strip().split(maxsplit=1)[0] if line.strip() else ""
        if not name.startswith("lib") or ".so" not in name:
            continue
        dependencies.append(name)
        if forbidden.match(name):
            raise RuntimeError(
                f"dedicated server depends on forbidden presentation, GPU or physical-audio library {name}:\n"
                f"{result.stdout}")
    print(f"SIGNAL_RELAY_SERVER_LINK_CLOSURE=PASS; shared_libraries={len(dependencies)}; forbidden=none")
    return len(dependencies)


def _build_headless_server_environment(work_root: Path) -> dict[str, str]:
    environment = _build_environment("Linux", work_root)
    for name in ("DISPLAY", "WAYLAND_DISPLAY", "XDG_RUNTIME_DIR", "XAUTHORITY", "XDG_SESSION_TYPE"):
        environment.pop(name, None)
    forbidden = (
        "DISPLAY", "WAYLAND_DISPLAY", "XDG_RUNTIME_DIR", "XAUTHORITY", "XDG_SESSION_TYPE", "VK_ICD_FILENAMES",
        "VK_DRIVER_FILES", "VK_LAYER_PATH", "ALSA_CONFIG_PATH", "PULSE_SERVER",
        "PULSEFORGE_PRIVATE_PLAYER_NULL_AUDIO", "SDL_AUDIODRIVER", "ALSOFT_DRIVERS",
    )
    present = sorted(name for name in forbidden if name in environment)
    if present:
        raise RuntimeError(f"dedicated-server environment contains display, GPU or audio overrides: {present}")
    print("SIGNAL_RELAY_SERVER_ENVIRONMENT=PASS; display=absent; Vulkan=absent; audio_overrides=absent")
    return environment


def _read_server_ready(process: subprocess.Popen[bytes], log_path: Path, timeout: float) -> tuple[int, str]:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        text = log_path.read_text(encoding="utf-8", errors="replace") if log_path.exists() else ""
        match = re.search(r"PULSEFORGE_SERVER_READY=1 port=(\d+)\b", text)
        if match:
            port = int(match.group(1))
            if not 1 <= port <= 65535:
                raise RuntimeError(f"dedicated server reported invalid port {port}")
            print(f"SIGNAL_RELAY_SERVER_READY=PASS; port={port}; stdout={text.strip()}")
            return port, text
        if process.poll() is not None:
            break
        time.sleep(0.1)
    tail = log_path.read_text(encoding="utf-8", errors="replace") if log_path.exists() else ""
    raise RuntimeError(f"dedicated server did not become ready: {tail[-8000:]}")


def _write_profile(source_profile: Path, destination: Path) -> None:
    profile = json.loads(source_profile.read_text(encoding="utf-8"))
    profile["targetPlatform"] = "Linux"
    profile["architecture"] = "x64"
    profile["configuration"] = "Debug"
    profile["renderer"] = "Vulkan"
    profile["defaultOutputPath"] = "Build/Exports/SignalRelayMultiplayerAcceptance"
    profile["window"] = {"width": 1280, "height": 720}
    destination.write_text(json.dumps(profile, indent=2) + "\n", encoding="utf-8")


def _launch_client(
    executable: Path,
    content_root: Path,
    port: int,
    role: str,
    cwd: Path,
    log_path: Path,
    environment: dict[str, str],
) -> subprocess.Popen[bytes]:
    log = log_path.open("wb")
    command = [str(executable), "--cooked-content", str(content_root), "--connect", f"127.0.0.1:{port}"]
    print(f"SIGNAL_RELAY_PLAYER_COMMAND={command!r}; role={role}; cwd={cwd}")
    try:
        process = subprocess.Popen(command, cwd=cwd, env=environment, stdout=log, stderr=subprocess.STDOUT)
    finally:
        log.close()
    return process


def _wait_for_client_marker(
    client: tuple[str, subprocess.Popen[bytes], Path], marker: str, timeout: int
) -> None:
    role, process, log_path = client
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        output = log_path.read_text(encoding="utf-8", errors="replace") if log_path.exists() else ""
        if marker in output:
            print(f"SIGNAL_RELAY_CLIENT_MARKER=PASS; role={role}; marker={marker}")
            return
        if process.poll() is not None:
            raise RuntimeError(f"packaged {role} Player exited before marker {marker!r}:\n{output[-12000:]}")
        time.sleep(0.1)
    output = log_path.read_text(encoding="utf-8", errors="replace") if log_path.exists() else ""
    raise RuntimeError(f"packaged {role} Player did not reach marker {marker!r}:\n{output[-12000:]}")


def _read_player_number(client: tuple[str, subprocess.Popen[bytes], Path]) -> int:
    role, _, log_path = client
    output = log_path.read_text(encoding="utf-8", errors="replace") if log_path.exists() else ""
    match = re.search(r"PULSEFORGE_SIGNAL_RELAY_PACKAGE_CONNECTED=PASS; players=\d+; player_number=(\d+)", output)
    if not match:
        raise RuntimeError(f"packaged {role} Player did not report its assigned slot:\n{output[-12000:]}")
    return int(match.group(1))


def _wait_for_clients(clients: list[tuple[str, subprocess.Popen[bytes], Path]], timeout: int) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if all(process.poll() is not None for _, process, _ in clients):
            break
        time.sleep(0.1)
    else:
        diagnostics = []
        for role, process, log_path in clients:
            output = log_path.read_text(encoding="utf-8", errors="replace") if log_path.exists() else ""
            diagnostics.append(f"{role} exit={process.poll()} log tail:\n{output[-12000:]}")
        raise RuntimeError(
            "packaged Signal Relay Players exceeded the bounded gameplay timeout;\n" + "\n".join(diagnostics))

    for role, process, log_path in clients:
        output = log_path.read_text(encoding="utf-8", errors="replace")
        if process.returncode != 0:
            raise RuntimeError(f"packaged {role} Player exited {process.returncode}:\n{output[-12000:]}")
        expected_players = 3 if role in ("late-observer", "reconnect-observer") else 2
        required = (
            f"PULSEFORGE_SIGNAL_RELAY_PACKAGE_CONNECTED=PASS; players={expected_players}",
            "PULSEFORGE_SIGNAL_RELAY_PACKAGE=PASS;",
            "PULSEFORGE_SIGNAL_RELAY_PACKAGE_SHUTDOWN=PASS",
            "Submitted ",
        )
        if role != "disconnect-observer":
            required += ("PULSEFORGE_SIGNAL_RELAY_PACKAGE_RESET=PASS",)
        else:
            required += ("PULSEFORGE_SIGNAL_RELAY_PACKAGE_DISCONNECT=PASS; score=100",)
        missing = [marker for marker in required if marker not in output]
        if role == "driver":
            missing.extend(marker for marker in (
                "PULSEFORGE_SIGNAL_RELAY_PACKAGE_SCORE_050=PASS",
                "PULSEFORGE_SIGNAL_RELAY_PACKAGE_SCORE_100=PASS",
                "PULSEFORGE_SIGNAL_RELAY_PACKAGE_SCORE_200=PASS",
                "PULSEFORGE_SIGNAL_RELAY_PACKAGE_LATE_JOIN=PASS; players=3; active_score=050",
                "PULSEFORGE_SIGNAL_RELAY_PACKAGE_DISCONNECT=PASS; players=2; active_score=100",
                "PULSEFORGE_SIGNAL_RELAY_PACKAGE_RECONNECT=PASS; players=3; active_score=100",
            ) if marker not in output)
        elif role in ("observer", "late-observer"):
            if "PULSEFORGE_SIGNAL_RELAY_PACKAGE_SCORE_SEQUENCE=PASS" not in output:
                missing.append("PULSEFORGE_SIGNAL_RELAY_PACKAGE_SCORE_SEQUENCE=PASS")
        elif role == "reconnect-observer":
            for marker in (
                "PULSEFORGE_SIGNAL_RELAY_PACKAGE_RECONNECTED=PASS; players=3;",
            ):
                if marker not in output:
                    missing.append(marker)
        if role in ("driver", "late-observer", "reconnect-observer"):
            observed_resets = {
                int(round_number)
                for round_number in re.findall(
                    r"PULSEFORGE_SIGNAL_RELAY_PACKAGE_RESET=PASS; (?:driver|observer) round=(\d+);", output)
            }
            if observed_resets != {1, 2, 3}:
                missing.append(f"three distinct authoritative round resets; observed={sorted(observed_resets)}")
            if "PULSEFORGE_SIGNAL_RELAY_PACKAGE_THREE_ROUNDS=PASS; rounds=3" not in output:
                missing.append("PULSEFORGE_SIGNAL_RELAY_PACKAGE_THREE_ROUNDS=PASS; rounds=3")
            score_markers = {
                "driver": ("SCORE_050", "SCORE_100", "SCORE_200"),
                "late-observer": ("SCORE_SEQUENCE",),
                "reconnect-observer": ("RECONNECT_SCORE",),
            }[role]
            for score_marker in score_markers:
                observed_score_rounds = {
                    int(round_number)
                    for round_number in re.findall(
                        rf"PULSEFORGE_SIGNAL_RELAY_PACKAGE_{score_marker}=PASS; round=(\d+);", output)
                }
                if observed_score_rounds != {1, 2, 3}:
                    missing.append(
                        f"{score_marker} for rounds 1, 2 and 3; observed={sorted(observed_score_rounds)}")
        if missing:
            raise RuntimeError(f"packaged {role} Player omitted {missing}:\n{output[-12000:]}")
        print(f"SIGNAL_RELAY_PACKAGED_PLAYER={role.upper()}_PASS; exit={process.returncode}; log={log_path}")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--export", type=Path, required=True)
    parser.add_argument("--server", type=Path, required=True)
    parser.add_argument("--template-root", type=Path, required=True)
    parser.add_argument("--template-descriptor", type=Path, required=True)
    parser.add_argument("--source-project", type=Path, required=True)
    parser.add_argument("--timeout-seconds", type=int, default=180)
    args = parser.parse_args()

    for path in (args.export, args.server, args.template_root, args.template_descriptor, args.source_project):
        if not path.exists():
            raise RuntimeError(f"required multiplayer package input is missing: {path}")
    if sys.platform != "linux":
        raise RuntimeError("packaged Signal Relay multiplayer acceptance is registered for Linux only")

    temporary_parent = Path(os.environ.get("RUNNER_TEMP", tempfile.gettempdir())).resolve()
    temporary_parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="PulseForge Signal Relay Multiplayer ", dir=temporary_parent) as temporary:
        root = Path(temporary).resolve(strict=True)
        source_root = root / "Disposable Source Project"
        shutil.copytree(args.source_project.resolve(strict=True).parent, source_root,
                        ignore=shutil.ignore_patterns(".pulseforge", "Build"), symlinks=False)
        if any(path.is_symlink() for path in source_root.rglob("*")):
            raise RuntimeError("Signal Relay source copy contains a linked path")
        project = source_root / args.source_project.name
        profile = root / "Signal Relay Linux Debug Acceptance.pfbuildprofile"
        _write_profile(args.source_project.with_name("SignalRelay.pfbuildprofile"), profile)
        unrelated_cwd = root / "Unrelated Working Directory"
        unrelated_cwd.mkdir()
        system_icd = find_lavapipe_manifest()
        export_environment = _build_environment("Linux", root / "Export User Data", system_icd)
        configure_linux_xvfb_environment(export_environment)
        packages = []
        for index in (1, 2):
            package_stage = root / f"Export Candidate {index}"
            export = [str(args.export.resolve()), "--profile", str(profile), "--project", str(project),
                      "--template-root", str(args.template_root.resolve()), "--template-descriptor",
                      str(args.template_descriptor.resolve()), "--output", str(package_stage)]
            print(run(export, unrelated_cwd, args.timeout_seconds, environment=export_environment))
            if not package_stage.is_dir():
                raise RuntimeError(f"PulseForgeExport reported success without publishing client package {index}")
            package = root / f"Relocated Signal Relay Client {index}"
            package_stage.rename(package)
            packages.append(package)
        shutil.rmtree(source_root)
        if source_root.exists():
            raise RuntimeError("source project remained available after exporting Signal Relay")
        package_hashes = [digest_tree(package) for package in packages]
        players = [package / "PulseForgeCookedGame" for package in packages]
        contents = [package / "Content" for package in packages]
        if any(not player.is_file() for player in players) or any(not content.is_dir() for content in contents):
            raise RuntimeError("an exported package is missing its Player executable or cooked Content directory")
        if package_hashes[0] != package_hashes[1]:
            raise RuntimeError("independently exported Signal Relay packages differ before launch")
        original_modes = [(path, path.stat().st_mode) for package in packages
                          for path in [package, *package.rglob("*")]]
        try:
            readonly_count = sum(_make_read_only(package) for package in packages)
        except Exception:
            for path, mode in reversed(original_modes):
                if path.exists():
                    path.chmod(mode)
            raise
        print(f"SIGNAL_RELAY_PACKAGE_RELOCATED=PASS; independent_exports=2; files_each={len(package_hashes[0])}; "
              f"read_only_entries={readonly_count}; source_removed=1; cwd=unrelated")

        server_log = root / "dedicated-server.log"
        server: subprocess.Popen[bytes] | None = None
        server_prefix = ""
        xvfb = None
        clients: list[tuple[str, subprocess.Popen[bytes], Path]] = []
        try:
            _verify_headless_server_runtime(args.server)
            server_environment = _build_headless_server_environment(root / "Server User Data")
            with server_log.open("wb") as server_stream:
                server = subprocess.Popen([str(args.server.resolve()), "--content-root", str(contents[0]), "--port", "0"],
                                          cwd=unrelated_cwd, env=server_environment, stdout=server_stream,
                                          stderr=subprocess.STDOUT)
            port, server_prefix = _read_server_ready(server, server_log, 30)
            desktop_environment = _build_environment("Linux", root / "Xvfb User Data", system_icd)
            configure_linux_xvfb_environment(desktop_environment)
            xvfb, display = start_linux_xvfb(root, desktop_environment)
            desktop_environment["DISPLAY"] = display
            verify_linux_xvfb_display(display)
            desktop_environment["PULSEFORGE_PRIVATE_PLAYER_NULL_AUDIO"] = "1"

            for index, role in enumerate(("driver", "disconnect-observer")):
                environment = _build_environment("Linux", root / f"{role} Runtime", system_icd)
                configure_linux_xvfb_environment(environment)
                environment["DISPLAY"] = display
                environment["PULSEFORGE_PRIVATE_PLAYER_NULL_AUDIO"] = "1"
                environment["PULSEFORGE_SIGNAL_RELAY_PACKAGE_ACCEPTANCE"] = role
                log_path = root / f"packaged-{role}.log"
                process = _launch_client(players[index], contents[index], port, role, unrelated_cwd, log_path, environment)
                clients.append((role, process, log_path))

            _wait_for_client_marker(clients[0], "PULSEFORGE_SIGNAL_RELAY_PACKAGE_SCORE_050=PASS", 60)
            role = "late-observer"
            environment = _build_environment("Linux", root / f"{role} Runtime", system_icd)
            configure_linux_xvfb_environment(environment)
            environment["DISPLAY"] = display
            environment["PULSEFORGE_PRIVATE_PLAYER_NULL_AUDIO"] = "1"
            environment["PULSEFORGE_SIGNAL_RELAY_PACKAGE_ACCEPTANCE"] = role
            log_path = root / "packaged-late-observer.log"
            process = _launch_client(players[1], contents[1], port, role, unrelated_cwd, log_path, environment)
            clients.append((role, process, log_path))

            _wait_for_client_marker(clients[1], "PULSEFORGE_SIGNAL_RELAY_PACKAGE_DISCONNECT=PASS; score=100", 120)
            try:
                disconnect_exit = clients[1][1].wait(timeout=10)
            except subprocess.TimeoutExpired as error:
                output = clients[1][2].read_text(encoding="utf-8", errors="replace")
                raise RuntimeError(f"disconnecting packaged Player did not exit cleanly:\n{output[-12000:]}") from error
            if disconnect_exit != 0:
                output = clients[1][2].read_text(encoding="utf-8", errors="replace")
                raise RuntimeError(f"disconnecting packaged Player exited {disconnect_exit}:\n{output[-12000:]}")
            _wait_for_client_marker(
                clients[0], "PULSEFORGE_SIGNAL_RELAY_PACKAGE_DISCONNECT=PASS; players=2; active_score=100", 30)

            role = "reconnect-observer"
            environment = _build_environment("Linux", root / f"{role} Runtime", system_icd)
            configure_linux_xvfb_environment(environment)
            environment["DISPLAY"] = display
            environment["PULSEFORGE_PRIVATE_PLAYER_NULL_AUDIO"] = "1"
            environment["PULSEFORGE_SIGNAL_RELAY_PACKAGE_ACCEPTANCE"] = role
            log_path = root / "packaged-reconnect-observer.log"
            process = _launch_client(players[1], contents[1], port, role, unrelated_cwd, log_path, environment)
            clients.append((role, process, log_path))
            _wait_for_client_marker(
                clients[-1], "PULSEFORGE_SIGNAL_RELAY_PACKAGE_RECONNECTED=PASS; players=3;", 60)

            print("SIGNAL_RELAY_NETWORK_SETUP=PASS; displayless authoritative server; two exported packages; "
                  "late join at score 050; one Player disconnects at score 100 and reconnects into its slot")
            _wait_for_clients(clients, args.timeout_seconds)
            disconnected_slot = _read_player_number(clients[1])
            reconnected_slot = _read_player_number(clients[-1])
            if disconnected_slot != reconnected_slot:
                raise RuntimeError(
                    f"reconnected Player received slot {reconnected_slot}; disconnected Player owned slot {disconnected_slot}")
            print(f"SIGNAL_RELAY_RECONNECT_SLOT_REUSE=PASS; slot={reconnected_slot}")
        finally:
            for _, process, _ in clients:
                if process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait(timeout=5)
            if xvfb is not None:
                stop_linux_xvfb(xvfb)
            if server is not None and server.poll() is None:
                server.terminate()
            if server is not None:
                try:
                    server.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    server.kill()
                    server.wait(timeout=5)
            for path, mode in reversed(original_modes):
                if path.exists():
                    path.chmod(mode)

        server_output = server_log.read_text(encoding="utf-8", errors="replace")
        if "PULSEFORGE_SERVER_STOP=PASS" not in server_output:
            raise RuntimeError(f"dedicated server did not stop cleanly; prefix={server_prefix!r}; log={server_output[-8000:]}")
        if [digest_tree(package) for package in packages] != package_hashes:
            raise RuntimeError("a read-only exported multiplayer package changed during the session")
        print("SIGNAL_RELAY_PACKAGED_MULTIPLAYER=PASS; two independent exports; late join, disconnect, reconnect; "
              "three authoritative rounds each score=200 then reset=000; "
              "clean server shutdown; packages unchanged")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except Exception as error:
        print(f"SIGNAL_RELAY_PACKAGED_MULTIPLAYER=FAIL; {error}", file=sys.stderr)
        raise SystemExit(1)
