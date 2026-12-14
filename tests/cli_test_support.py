"""Hermetic environments and exception-safe process ownership for CLI tests."""

from __future__ import annotations

from collections.abc import Iterable
from contextlib import contextmanager
import json
import os
from pathlib import Path
import select
import signal
import subprocess  # The CLI ownership fixtures patch this launch seam.
import sys
import time

from timeout_support import DEFAULT_DEBUG_TIMEOUT_SECONDS, test_timeout


ENVIRONMENT_ALLOWLIST = (
    "PATH", "LANG", "LC_ALL", "LC_CTYPE", "LD_LIBRARY_PATH", "LD_PRELOAD",
    "DYLD_LIBRARY_PATH", "DYLD_FALLBACK_LIBRARY_PATH", "ASAN_OPTIONS",
    "UBSAN_OPTIONS", "LSAN_OPTIONS", "TSAN_OPTIONS", "MSAN_OPTIONS",
    "ASAN_SYMBOLIZER_PATH", "LLVM_SYMBOLIZER_PATH", "TMPDIR", "TZ",
    "AVA_DEBUG_NO_TIMEOUT", "AVA_DEBUG_NO_TIMEOUT_SECONDS",
    # CTest pins automatic session titles off so scripted providers see only
    # the requests their scenarios expect.
    "AVA_SESSION_TITLES",
)


def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def isolated_environment(root: Path, tmpdir: Path | None = None) -> dict[str, str]:
    """Retain loader/sanitizer settings, never ambient credentials or proxies."""
    environment = {name: os.environ[name] for name in ENVIRONMENT_ALLOWLIST if name in os.environ}
    for name, child in (
        ("HOME", "home"), ("XDG_CONFIG_HOME", "config"),
        ("XDG_STATE_HOME", "state"), ("XDG_DATA_HOME", "data"),
        ("XDG_CACHE_HOME", "cache"), ("XDG_RUNTIME_DIR", "runtime"),
    ):
        directory = root / child
        directory.mkdir(parents=True, exist_ok=True, mode=0o700)
        directory.chmod(0o700)
        environment[name] = str(directory)
    temporary = tmpdir if tmpdir is not None else root / "tmp"
    temporary.mkdir(parents=True, exist_ok=True, mode=0o700)
    rcfile = root / "libcwdrc"
    rcfile.write_text("silent = on\nchannels_default = off\n", encoding="utf-8")
    rcfile.chmod(0o600)
    environment.update({
        "TERM": "dumb", "NO_COLOR": "1", "TMPDIR": str(temporary),
        "LIBCWD_RCFILE_NAME": str(rcfile), "no_proxy": "*", "NO_PROXY": "*",
    })
    return environment


def _require_procfs() -> None:
    """Fail before admitting a child when Linux descendant custody is unavailable."""
    if not sys.platform.startswith("linux"):
        raise RuntimeError("CLI descendant ownership requires Linux procfs and child subreapers")
    try:
        Path("/proc/self/stat").read_text()
        Path(f"/proc/self/task/{os.getpid()}/children").read_text()
    except OSError as error:
        raise RuntimeError(f"CLI descendant ownership requires readable procfs: {error}") from error


def _process_status(entry: Path) -> tuple[str, int, int] | None:
    try:
        fields = (entry / "stat").read_text(errors="replace").rsplit(")", 1)[1].split(None, 3)
    except (FileNotFoundError, ProcessLookupError):
        return None
    return fields[0], int(fields[1]), int(fields[2])


def _process_rows():
    for entry in Path("/proc").iterdir():
        if entry.name.isdecimal():
            status = _process_status(entry)
            if status is not None:
                yield int(entry.name), *status


def process_group_is_live(pgid: int) -> bool:
    """Linux zombies/dead members cannot execute and are not survivors."""
    # A settled group is the common cleanup path. Only ESRCH proves the
    # whole group is gone; a reaped leader alone does not.
    try:
        os.killpg(pgid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    try:
        leader = _process_status(Path(f"/proc/{pgid}"))
        if leader is not None:
            state, _, group = leader
            if group == pgid and state not in ("Z", "X", "x"):
                return True
        return any(group == pgid and state not in ("Z", "X", "x")
                   for _pid, state, _parent, group in _process_rows())
    except OSError:
        # An unreadable stat file is not evidence of disappearance.
        return True


def descendant_process_groups(pid: int) -> set[int]:
    """Snapshot groups belonging to an admitted CLI operation for leak checks."""
    rows = {child: (state, parent, group) for child, state, parent, group in _process_rows()}
    descendants = {pid}
    while True:
        discovered = {child for child, (_state, parent, _group) in rows.items() if parent in descendants}
        if discovered <= descendants:
            break
        descendants.update(discovered)
    return {group for child, (state, _parent, group) in rows.items()
            if child in descendants and state not in ("Z", "X", "x")}


def wait_for_process_groups_absent(groups: set[int], timeout: float) -> None:
    _wait_for_process_groups_absent(groups, test_timeout(timeout))


def _wait_for_process_groups_absent(groups: set[int], timeout: float) -> None:
    deadline = time.monotonic() + timeout
    while True:
        live = {group for group in groups if process_group_is_live(group)}
        if not live:
            return
        if time.monotonic() >= deadline:
            raise RuntimeError(f"CLI left executable members in process groups {sorted(live)}")
        time.sleep(0.01)


def _pending_shell_leader(pid: int) -> bool:
    # A generated shell can be interrupted while its child is still opening the
    # input FIFO, before setsid runs. Only that shell's unreaped direct child is
    # eligible for the PID fallback; never signal an unrelated numeric PID.
    if pid == os.getpid():
        return False
    status = _process_status(Path(f"/proc/{pid}"))
    if status is None:
        return False
    state, parent, group = status
    return parent == os.getppid() and group != pid and state not in ("Z", "X", "x")


def terminate_process_group(pgid: int) -> None:
    """Stop an owned private group, including descendants of an exited leader."""
    if pgid <= 1 or pgid == os.getpgrp():
        raise ValueError("refusing an unowned process group")
    for sig in (signal.SIGTERM, signal.SIGKILL):
        grouped = process_group_is_live(pgid)
        if not grouped and not _pending_shell_leader(pgid):
            return
        try:
            if grouped:
                os.killpg(pgid, sig)
            else:
                os.kill(pgid, sig)
        except ProcessLookupError:
            continue
        deadline = time.monotonic() + test_timeout(3)
        while process_group_is_live(pgid) or _pending_shell_leader(pgid):
            if time.monotonic() >= deadline:
                break
            time.sleep(0.01)
    if process_group_is_live(pgid) or _pending_shell_leader(pgid):
        raise RuntimeError(f"owned process group {pgid} still has executable members after SIGKILL")


def _owned_children() -> list[int]:
    return [int(pid) for pid in Path(f"/proc/self/task/{os.getpid()}/children").read_text().split()]


def _reap_adopted_zombies(leader_pid: int) -> list[int]:
    """Do init's reaping duty continuously, without terminating a live child."""
    reaped = []
    for pid in _owned_children():
        if pid == leader_pid:
            continue
        try:
            collected, _status = os.waitpid(pid, os.WNOHANG)
        except ChildProcessError:
            continue
        if collected:
            reaped.append(collected)
    return reaped


def _reap_descendants(process) -> list[int]:
    """A dedicated subreaper has no unrelated children; adoption retains custody."""
    term_deadline = time.monotonic() + test_timeout(0.25)
    kill_deadline = time.monotonic() + test_timeout(5)
    reaped = []
    signaled = set()
    while True:
        children = _owned_children()
        force = time.monotonic() >= term_deadline
        for pid in children:
            sig = signal.SIGKILL if force and (pid, signal.SIGTERM) in signaled else signal.SIGTERM
            if (pid, sig) in signaled:
                continue
            try:
                group = os.getpgid(pid)
                if group == pid:
                    os.killpg(group, sig)
                os.kill(pid, sig)
            except ProcessLookupError:
                pass
            signaled.add((pid, sig))
        while True:
            try:
                pid, status = os.waitpid(-1, os.WNOHANG)
            except ChildProcessError:
                return reaped
            if pid == 0:
                break
            if pid == process.pid:
                process.returncode = os.waitstatus_to_exitcode(status)
            else:
                reaped.append(pid)
        if time.monotonic() >= kill_deadline:
            raise RuntimeError(f"CLI owner could not reap adopted descendants: {_owned_children()}")
        time.sleep(0.005)


def _custodian_main(command, control=None, pass_fds=()) -> int:
    """Run in a fresh interpreter, isolated from every other harness launch."""
    import ctypes

    _require_procfs()
    libc = ctypes.CDLL(None, use_errno=True)
    if libc.prctl(36, 1, 0, 0, 0) != 0:  # PR_SET_CHILD_SUBREAPER
        raise OSError(ctypes.get_errno(), "cannot establish CLI descendant ownership")
    stop_signal = None

    def stop(number, _frame):
        nonlocal stop_signal
        stop_signal = number

    def publish(record):
        if control is not None:
            control.sendall(json.dumps(record).encode() + b"\n")

    process = None
    reported = False
    reaped = []
    wake_read, wake_write = os.pipe2(os.O_NONBLOCK | os.O_CLOEXEC)
    try:
        # Wake the existing reap loop as soon as a child exits. Keep its periodic
        # sweep as a backstop for the procfs child snapshot.
        signal.set_wakeup_fd(wake_write, warn_on_full_buffer=False)
        signal.signal(signal.SIGCHLD, lambda *_: None)
        for number in (signal.SIGINT, signal.SIGTERM):
            signal.signal(number, stop)
        readers = [wake_read] if control is None else [wake_read, control]
        process = subprocess.Popen(command, start_new_session=True, pass_fds=pass_fds)
        publish({"started": process.pid})
        if control is not None:
            for descriptor in {*pass_fds, 0, 1, 2}:
                os.close(descriptor)
        while stop_signal is None:
            status = process.poll()
            reaped.extend(_reap_adopted_zombies(process.pid))
            if status is not None and not reported:
                publish({"status": status})
                reported = True
            if control is None and reported:
                break
            readable, _, _ = select.select(readers, [], [], 0.01)
            if wake_read in readable:
                os.read(wake_read, 4096)
            if control in readable:
                request = control.recv(1)
                if request in (b"", b"C"):
                    break
                raise RuntimeError(f"invalid CLI owner command: {request!r}")
    finally:
        for number in (signal.SIGINT, signal.SIGTERM):
            signal.signal(number, signal.SIG_IGN)
        try:
            if process is not None:
                reaped.extend(_reap_descendants(process))
                if not reported:
                    publish({"status": process.returncode})
                publish({"cleaned": reaped})
        finally:
            signal.set_wakeup_fd(-1)
            os.close(wake_read)
            os.close(wake_write)
    return 128 + stop_signal if stop_signal is not None else process.returncode


class OwnedProcess:
    """Popen-like leader handle backed by a separate Linux descendant custodian.

    wait/poll never activate the safety net: product settlement assertions may
    inspect the real leader and its children before cleanup is requested.
    """

    def __init__(self, command, **options):
        import socket
        import threading

        _require_procfs()
        if "start_new_session" in options:
            raise ValueError("owned launches always establish private sessions")
        # Never inherit the stdin of CTest: `ava --print` reads a non-terminal stdin until EOF, so an inherited
        # pipe or socket that stays open would make it hang until the test times out.
        options.setdefault("stdin", subprocess.DEVNULL)
        self.args = command
        self.returncode = None
        self.pid = None
        self.reaped_descendants = []
        self._cleaned = False
        self._buffer = b""
        self._io_thread = None
        self._io_result = None
        self._io_error = None
        self._lock = threading.RLock()
        self._control, child_control = socket.socketpair()
        inherited = tuple(options.pop("pass_fds", ()))
        try:
            self._owner = subprocess.Popen(
                [sys.executable, "-S", str(Path(__file__).resolve()), "own", str(child_control.fileno()),
                 json.dumps(inherited), *command],
                start_new_session=True, pass_fds=(*inherited, child_control.fileno()), **options,
            )
        except BaseException:
            self._control.close()
            raise
        finally:
            child_control.close()
        self.stdin = self._owner.stdin
        self.stdout = self._owner.stdout
        self.stderr = self._owner.stderr
        try:
            deadline = time.monotonic() + test_timeout(8)
            while self.pid is None:
                self._receive(max(0, deadline - time.monotonic()))
                if self.pid is None and time.monotonic() >= deadline:
                    raise RuntimeError("CLI custodian did not acknowledge launch")
        except BaseException as error:
            try:
                self.cleanup()
            except Exception as cleanup_error:
                raise RuntimeError(f"{error}; descendant cleanup failed: {cleanup_error}") from error
            raise

    def _receive(self, timeout):
        readable, _, _ = select.select([self._control], [], [], timeout)
        if not readable:
            return
        data = self._control.recv(65536)
        if not data:
            if self._cleaned:
                return
            raise RuntimeError("CLI custodian closed its control channel before cleanup")
        self._buffer += data
        while b"\n" in self._buffer:
            line, self._buffer = self._buffer.split(b"\n", 1)
            record = json.loads(line)
            if "error" in record:
                raise RuntimeError(f"CLI custodian failed: {record['error']}")
            if "started" in record:
                self.pid = record["started"]
            if "status" in record:
                self.returncode = record["status"]
            if "cleaned" in record:
                self.reaped_descendants = record["cleaned"]
                self._cleaned = True

    def poll(self):
        with self._lock:
            if self.returncode is None:
                self._receive(0)
            return self.returncode

    def wait(self, timeout=None):
        deadline = None if timeout is None else time.monotonic() + timeout
        with self._lock:
            while self.returncode is None:
                remaining = None if deadline is None else max(0, deadline - time.monotonic())
                self._receive(remaining)
                if self.returncode is None and deadline is not None and time.monotonic() >= deadline:
                    raise subprocess.TimeoutExpired(self.args, timeout)
            return self.returncode

    def send_signal(self, number):
        if self.poll() is None:
            try:
                os.kill(self.pid, number)
            except ProcessLookupError:
                pass

    def terminate(self):
        self.send_signal(signal.SIGTERM)

    def kill(self):
        self.send_signal(signal.SIGKILL)

    def communicate(self, input=None, timeout=None):
        import threading

        def collect():
            try:
                self._io_result = self._owner.communicate(input)
            except BaseException as error:
                self._io_error = error

        self._io_thread = threading.Thread(target=collect, name="cli-owner-io")
        self._io_thread.start()
        try:
            self.wait(timeout)
        finally:
            self.cleanup()
        if self._io_error is not None:
            raise self._io_error
        return self._io_result

    def cleanup(self):
        with self._lock:
            try:
                if not self._cleaned:
                    try:
                        self._control.sendall(b"C")
                    except BrokenPipeError:
                        pass
                    deadline = time.monotonic() + test_timeout(7)
                    while not self._cleaned:
                        self._receive(max(0, deadline - time.monotonic()))
                        if not self._cleaned and time.monotonic() >= deadline:
                            raise RuntimeError("CLI custodian exceeded its descendant cleanup deadline")
                status = self._owner.wait(timeout=test_timeout(3))
                if status != 0:
                    raise RuntimeError(f"CLI custodian exited {status}")
                if self._io_thread is not None:
                    self._io_thread.join(timeout=test_timeout(3))
                    if self._io_thread.is_alive():
                        raise RuntimeError("CLI output collector survived descendant cleanup")
            except BaseException:
                if self._owner.poll() is None:
                    self._owner.terminate()
                self._owner.wait(timeout=test_timeout(7))
                raise
            finally:
                if self._cleaned or self._owner.poll() is not None:
                    self._control.close()
                    for stream in (self.stdin, self.stdout, self.stderr):
                        if stream is not None:
                            stream.close()


def launch_owned(command, **options) -> OwnedProcess:
    return OwnedProcess(command, **options)


def cleanup_owned_processes(processes) -> None:
    """Finish every custodian before closing streams or deleting fixture roots."""
    errors = []
    for process in reversed(processes):
        try:
            process.cleanup()
        except Exception as error:
            errors.append(error)
    if errors:
        raise RuntimeError("owned child cleanup failed: " + "; ".join(map(str, errors)))


@contextmanager
def owned_popen(command, **options):
    process = launch_owned(command, **options)
    try:
        yield process
    finally:
        cleanup_owned_processes([process])


def run_owned(arguments, *, input=None, timeout=None, check=False, **options):
    """subprocess.run semantics with descendant custody on success and failure."""
    if input is not None:
        options["stdin"] = subprocess.PIPE
    with owned_popen(arguments, **options) as process:
        stdout, stderr = process.communicate(input, timeout=timeout)
        result = subprocess.CompletedProcess(arguments, process.returncode, stdout, stderr)
        if check:
            result.check_returncode()
        return result


def _read_rpc_test_log(path: Path) -> str:
    try:
        return path.read_text(encoding="utf-8", errors="replace")
    except FileNotFoundError:
        return ""


def _cmake_driver_timeout(timeout: float) -> float:
    # Match ava_cli_timeouts' [1-9][0-9]* before delegating to the Python helper.
    if ("AVA_DEBUG_NO_TIMEOUT" in os.environ and
            os.environ.get("AVA_DEBUG_NO_TIMEOUT_SECONDS", "").startswith("0")):
        return DEFAULT_DEBUG_TIMEOUT_SECONDS
    return test_timeout(timeout)


def _wait_for_rpc(path, timeout, match, describe, *, child_pid=None, stderr_path=None):
    deadline = time.monotonic() + _cmake_driver_timeout(timeout)
    offset = 0
    child_proc = Path(f"/proc/{child_pid}") if child_pid is not None else None
    while True:
        # Observe exit before draining stdout, so a reply written just before
        # exit still wins over the liveness failure.
        child_exited = False
        if child_proc is not None:
            status = _process_status(child_proc)
            child_exited = status is None or status[0] in ("Z", "X", "x")
        try:
            with path.open("rb") as output:
                output.seek(offset)
                # Retry an incomplete line from its start, including split UTF-8 bytes.
                while (line := output.readline()).endswith(b"\n"):
                    offset += len(line)
                    result = match(json.loads(line))
                    if result is not None:
                        return result
        except FileNotFoundError:
            pass
        if child_exited or time.monotonic() >= deadline:
            reason = f"RPC child {child_pid} exited; " if child_exited else ""
            message = f"{reason}no {describe()} in {path}:\n{_read_rpc_test_log(path)}"
            if stderr_path is not None:
                message += f"\nRPC child stderr ({stderr_path}):\n{_read_rpc_test_log(stderr_path)}"
            raise RuntimeError(message)
        time.sleep(0.01)


def wait_for_responses(
    path: Path,
    request_ids: Iterable[str],
    timeout: float,
    *,
    child_pid: int | None = None,
    stderr_path: Path | None = None,
) -> None:
    """Wait for correlated terminal records, failing early if the fixture child exits."""
    pending = dict.fromkeys(request_ids)
    if not pending:
        raise ValueError("at least one RPC request ID is required")

    def match(record):
        request_id = record.get("id")
        if record.get("type") == "response" and isinstance(request_id, str):
            pending.pop(request_id, None)
            if not pending:
                return True
        return None

    def describe():
        return f"terminal RPC response for {', '.join(map(repr, pending))}"

    _wait_for_rpc(path, timeout, match, describe, child_pid=child_pid, stderr_path=stderr_path)


def _wait_for_rpc_string(path, timeout, record_type, request_id, field, **child):
    """Fetch a string from a response or a correlated event for the next request."""
    id_field = "id" if record_type == "response" else "correlation_id"
    members = field.split(".")

    def match(record):
        if record.get("type") != record_type or record.get(id_field) != request_id:
            return None
        value = record
        try:
            for member in members:
                value = value[int(member)] if isinstance(value, list) else value[member]
        except (KeyError, IndexError, TypeError, ValueError):
            value = None
        if not isinstance(value, str) or not value:
            message = (f"expected nonempty RPC string at {field!r} in {record_type} for {request_id!r}"
                       f" in {path}:\n{json.dumps(record)}")
            stderr_path = child.get("stderr_path")
            if stderr_path is not None:
                message += f"\nRPC child stderr ({stderr_path}):\n{_read_rpc_test_log(stderr_path)}"
            raise RuntimeError(message)
        return value

    return _wait_for_rpc(path, timeout, match, lambda: f"{record_type} for {request_id!r}", **child)


def _approve_rpc_permissions(path, timeout, request_id, reason, **child):
    """Reply to the permission events of one prompt, then return at its terminal response."""
    replied = set()

    def match(record):
        if record.get("type") == "response" and record.get("id") == request_id:
            return True
        if record.get("type") == "permission_requested" and record.get("correlation_id") == request_id:
            resolver = record["payload"]["resolver_request_id"]
            if resolver not in replied:
                print(json.dumps({
                    "id": f"reply-{resolver}", "type": "permission_reply", "request_id": resolver,
                    "correlation_id": request_id, "decision": "allow", "reason": reason,
                }), flush=True)
                replied.add(resolver)
        return None

    _wait_for_rpc(path, timeout, match, lambda: f"terminal RPC response for {request_id!r}", **child)


def wait_for_response(path: Path, request_id: str, timeout: float) -> None:
    """Wait for a single correlated terminal record."""
    wait_for_responses(path, (request_id,), timeout)


if __name__ == "__main__":
    if len(sys.argv) > 2 and sys.argv[1] == "run":
        raise SystemExit(_custodian_main(sys.argv[2:]))
    if len(sys.argv) > 4 and sys.argv[1] == "own":
        import socket

        channel = socket.socket(fileno=int(sys.argv[2]))
        try:
            _custodian_main(sys.argv[4:], channel, tuple(json.loads(sys.argv[3])))
        except BaseException as error:
            channel.sendall(json.dumps({"error": str(error)}).encode() + b"\n")
            raise SystemExit(1)
        finally:
            channel.close()
        raise SystemExit(0)
    if len(sys.argv) == 5 and sys.argv[1] == "wait-response":
        wait_for_response(Path(sys.argv[2]), sys.argv[3], float(sys.argv[4]))
        raise SystemExit(0)
    if len(sys.argv) >= 5 and sys.argv[1] in ("wait-responses", "wait-rpc-string", "approve-rpc-permissions"):
        command, *arguments = sys.argv[1:]
        child = {}
        if arguments[0] == "--child":
            child = {"child_pid": int(arguments[1]), "stderr_path": Path(arguments[2])}
            arguments = arguments[3:]
        suffix = {
            "wait-responses": "ID [ID ...]",
            "wait-rpc-string": "TYPE ID FIELD",
            "approve-rpc-permissions": "ID REASON",
        }[command]
        if (len(arguments) < 3 or
                command == "wait-rpc-string" and len(arguments) != 5 or
                command == "approve-rpc-permissions" and len(arguments) != 4):
            raise SystemExit(f"usage: {command} [--child PID STDERR] PATH SECONDS {suffix}")
        path = Path(arguments[0])
        timeout = float(arguments[1])
        rest = arguments[2:]
        if command == "wait-responses":
            wait_for_responses(path, rest, timeout, **child)
        elif command == "wait-rpc-string":
            print(json.dumps(_wait_for_rpc_string(path, timeout, *rest, **child)))
        else:
            _approve_rpc_permissions(path, timeout, *rest, **child)
        raise SystemExit(0)
    if not (len(sys.argv) == 3 and sys.argv[1] in ("terminate-group", "group-live") or
            len(sys.argv) == 4 and sys.argv[1] == "wait-group-absent"):
        raise SystemExit(
            "usage: cli_test_support.py {terminate-group|group-live} PGID | wait-group-absent PGID SECONDS | "
            "wait-response PATH ID SECONDS | wait-responses [--child PID STDERR] PATH SECONDS ID [ID ...] | "
            "wait-rpc-string [--child PID STDERR] PATH SECONDS TYPE ID FIELD | "
            "approve-rpc-permissions [--child PID STDERR] PATH SECONDS ID REASON"
        )
    try:
        group = int(sys.argv[2])
        if group <= 1 or group == os.getpgrp():
            raise ValueError("refusing an unowned process group")
        live = process_group_is_live(group) if sys.argv[1] == "group-live" else None
    except Exception as error:
        print(f"process-group fixture failed: {error}", file=sys.stderr)
        raise SystemExit(2)
    if live is not None:
        raise SystemExit(0 if live else 1)
    if sys.argv[1] == "wait-group-absent":
        _wait_for_process_groups_absent({group}, _cmake_driver_timeout(float(sys.argv[3])))
    else:
        terminate_process_group(group)
