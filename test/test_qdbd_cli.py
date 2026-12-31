import contextlib
import itertools
import os
import re
import resource
import select
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest
import urllib.request

QDBD = sys.argv.pop(1)
QDB = sys.argv.pop(1) if len(sys.argv) > 1 and os.path.isfile(sys.argv[1]) else None
# Whether qdb is built with the client library, for its --connect mode.
CONNECT = QDB is not None and "--connect" in subprocess.run([QDB, "--help"], capture_output=True, text=True).stdout


def free_port():
    # Free on "::", where qdbd listens, and on 127.0.0.1, where the nodes and the test connect:
    # macOS gives a port of "::" that a socket on 127.0.0.1 holds, and that socket then gets the
    # connections.
    while True:
        with socket.socket(socket.AF_INET6, socket.SOCK_STREAM) as s:
            s.bind(("::", 0))
            port = s.getsockname()[1]
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
            try:
                s.bind(("127.0.0.1", port))
                return port
            except OSError:
                pass


def run(*args):
    return subprocess.run([QDBD, *args], capture_output=True, text=True, timeout=20)


def connects(port):
    try:
        socket.create_connection(("127.0.0.1", port), timeout=1).close()
        return True
    except OSError:
        return False


class Node:
    """A qdbd process. Its stderr goes to a file, so that a failure can show it."""

    def __init__(self, *args):
        self.args = args
        self.log = tempfile.TemporaryFile()
        self.proc = subprocess.Popen([QDBD, *args], stderr=self.log)

    def listens(self, port, timeout=10):
        deadline = time.time() + timeout
        while time.time() < deadline and self.proc.poll() is None:
            if connects(port):
                return True
            time.sleep(0.1)
        return False

    def stderr(self):
        self.log.seek(0)
        return self.log.read().decode(errors="replace")

    def stop(self):
        self.proc.kill()
        self.proc.wait()
        self.log.close()

    def __str__(self):
        return f"qdbd {' '.join(self.args)}\nexit code: {self.proc.poll()}\nstderr:\n{self.stderr()[-4000:]}"


@contextlib.contextmanager
def cluster(count, *args):
    """Starts nodes 1..count and waits until each listens; yields their --node ports, --http-port
    ports and the nodes. When another process took a port, the nodes start again on new ones."""
    for attempt in range(1, 6):
        # Distinct: Linux picks a port at random and may give one it gave a moment ago
        ports = []
        while len(ports) < 2 * count:
            if (port := free_port()) not in ports:
                ports.append(port)
        hosts = [arg for i in range(count) for arg in ("--node", f"127.0.0.1:{ports[i]}:{i + 1}")]
        nodes = []
        try:
            for i in range(count):
                nodes.append(Node(*hosts, "--node-id", str(i + 1), "--leader-id", "1",
                                  "--http-port", str(ports[count + i]), *args))
            down = next(((i, port) for i, node in enumerate(nodes)
                         for port in (ports[i], ports[count + i]) if not node.listens(port)), None)
            # A node that lost its bind may have passed: another process accepts on its port
            down = down or next(((i, ports[i]) for i, node in enumerate(nodes) if node.proc.poll() is not None), None)
            if down is None:
                yield ports, nodes
                return
            i, port = down
            if attempt == 5 or nodes[i].proc.poll() != 1 or "Cannot listen" not in nodes[i].stderr():
                raise AssertionError(f"node {i + 1} does not listen on port {port}: {nodes[i]}")
            print(f"node {i + 1}: {nodes[i].stderr().splitlines()[-1]}; starting again", file=sys.stderr)
        finally:
            for node in nodes:
                node.stop()


TABLES = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                      "regtest", "cases", "decimal_parquet", "tables")


# A stream of no end in practice, a statement over it that never returns a row, and one whose rows,
# one in a thousand, come faster than a slow reader takes them.
ENDLESS = "[synthetic]\nrows = 9000000000000\nrate = 1000000\ntime = ts\ncolumns = v i64 0 999\n"
ENDLESS_QUERY = "SELECT v FROM endless WHERE v < 0;"
FLOOD_QUERY = "SELECT ts, v FROM endless WHERE v = 0;"


def endless_data(test):
    """A data directory with the table endless, for the life of `test`."""
    data = test.enterContext(tempfile.TemporaryDirectory())
    with open(os.path.join(data, "endless.synthetic"), "w") as f:
        f.write(ENDLESS)
    return data


def drain(fd):
    """Reads `fd` until it ends, then closes it."""
    with contextlib.suppress(OSError):
        while os.read(fd, 4096):
            pass
    os.close(fd)


def start_qdb(test, *args, sigint=signal.SIG_DFL):
    """qdb with a terminal for stdin, as only a terminal gets the prompt, pipes for stdout and stderr, and
    the SIGINT action `sigint`, whatever the runner's; HOME is a new directory, so that the prompt keeps
    its history there. proc.type(text) types to the terminal."""
    home = test.enterContext(tempfile.TemporaryDirectory())
    terminal, stdin = os.openpty()
    proc = subprocess.Popen([QDB, *args], stdin=stdin, stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE, text=True, env={**os.environ, "HOME": home},
                            preexec_fn=lambda: signal.signal(signal.SIGINT, sigint))
    os.close(stdin)
    # Reads the terminal's echo away: readline sets the terminal up only once it has no output left.
    threading.Thread(target=drain, args=(terminal,), daemon=True).start()
    test.addCleanup(proc.kill)
    proc.type = lambda text: os.write(terminal, text.encode())
    return proc


def read_until(stream, text, timeout=60):
    """Reads the pipe `stream` until `text` comes, past the file object's buffer."""
    data = b""
    deadline = time.time() + timeout
    while text.encode() not in data:
        ready, _, _ = select.select([stream], [], [], max(0.0, deadline - time.time()))
        chunk = os.read(stream.fileno(), 4096) if ready else b""
        if not chunk:
            raise AssertionError(f"no {text!r} in {data.decode(errors='replace')!r}")
        data += chunk


def wait_for(condition, timeout=20):
    deadline = time.time() + timeout
    while not condition():
        if time.time() > deadline:
            return False
        time.sleep(0.1)
    return True


def interrupt_slow_reader(test, message, *args):
    """SIGINT once qdb prints FLOOD_QUERY to a reader of 4 KB per 10 ms: `message` and the answer of the
    next statement come within seconds, not once the answer buffered so far has printed."""
    proc = start_qdb(test, *args)
    out = bytearray()

    def read():
        with proc.stdout:
            while chunk := os.read(proc.stdout.fileno(), 4096):
                out.extend(chunk)
                time.sleep(0.01)

    threading.Thread(target=read, daemon=True).start()
    proc.type(FLOOD_QUERY + "\n")
    test.assertTrue(wait_for(lambda: b" | 0\n" in out), out[-200:])
    proc.send_signal(signal.SIGINT)
    read_until(proc.stderr, message, timeout=10)
    printed = len(out)
    proc.type("SELECT 6 * 7 AS answer;\n")
    test.assertTrue(wait_for(lambda: b"answer" in out[printed:], timeout=10), out[-200:])
    proc.type("exit\n")
    test.assertEqual(proc.wait(timeout=60), 0)
    proc.stderr.close()


def query(http_port, sql):
    req = urllib.request.Request(f"http://127.0.0.1:{http_port}/api/run",
                                 data=sql.encode())
    try:
        with urllib.request.urlopen(req, timeout=10) as r:
            return r.status, r.read().decode()
    except urllib.error.HTTPError as e:
        return e.code, e.read().decode()


class TestQdbdCli(unittest.TestCase):
    def test_node_ports_define_the_listen_ports(self):
        with cluster(2) as (ports, nodes):
            self.assertTrue(connects(ports[0]), "node 1 must listen on its --node port")
            self.assertTrue(connects(ports[1]), "node 2 must listen on its --node port")
            for node in nodes:
                self.assertIsNone(node.proc.poll(), f"a node exited: {node}")

    def test_plan_width_defaults_to_the_nodes_times_workers(self):
        for args, width in (
            (("--scheduler:workers=3",), 6),
            (("--scheduler:workers=3", "--scheduler:plan_width=7"), 7),
        ):
            with self.subTest(args=args), cluster(2, "--data", TABLES, *args) as (ports, nodes):
                for _ in range(20):  # the compute actors may still be joining
                    status, body = query(ports[2], "SELECT COUNT(*) FROM decimals")
                    if status != 503:
                        break
                    time.sleep(0.25)
                self.assertEqual(status, 200, body)
                self.assertIn(f"Query: lowered for plan width {width}", nodes[0].stderr())

    def test_jit_cache_dir_is_filled_by_the_first_query_and_hit_by_the_second(self):
        sql = "SELECT id % 7 AS k, SUM(d15) AS total FROM decimals GROUP BY id % 7"
        with tempfile.TemporaryDirectory() as tmp:
            cache = os.path.join(tmp, "missing", "jit")  # created by the daemon
            with cluster(2, "--data", TABLES, f"--jit:cache_dir={cache}") as (ports, _):

                def files():
                    return {os.path.join(d, f): os.stat(os.path.join(d, f)).st_mtime_ns
                            for d, _, names in os.walk(cache) for f in names}

                bodies = []
                snapshots = []
                for _ in range(2):
                    status, body = None, ""
                    for _ in range(20):  # the compute actors may still be joining
                        status, body = query(ports[2], sql)
                        if status != 503:
                            break
                        time.sleep(0.25)
                    self.assertEqual(status, 200, body)
                    bodies.append(sorted(body.splitlines()))
                    snapshots.append(files())
                self.assertTrue(snapshots[0], "the first query must write cache files")
                self.assertEqual(snapshots[0], snapshots[1], "the second query must only hit the cache")
                self.assertEqual(bodies[0], bodies[1])

    def test_queries_do_not_share_pruned_table_sources(self):
        with cluster(2, "--data", TABLES) as (ports, _):
            # The first query prunes "decimals" to id and d15; the second reads more of them.
            for sql, lines in (
                ("SELECT id % 7 AS k, SUM(d15) AS total FROM decimals GROUP BY id % 7", None),
                ("SELECT a.id, b.s FROM decimals a JOIN decimals b ON a.id = b.id", 257),  # 256 rows and the header
            ):
                status, body = None, ""
                for _ in range(20):  # the compute actors may still be joining
                    status, body = query(ports[2], sql)
                    if status != 503:
                        break
                    time.sleep(0.25)
                self.assertEqual(status, 200, body)
                if lines is not None:
                    self.assertEqual(len(body.splitlines()), lines, body[:200])

    def test_replaced_table_file_with_the_same_mtime_is_reopened(self):
        amounts = os.path.join(os.path.dirname(TABLES), "..", "decimal_input", "tables", "amounts.parquet")
        with tempfile.TemporaryDirectory() as tmp:
            table = os.path.join(tmp, "t.parquet")
            shutil.copyfile(os.path.join(TABLES, "decimals.parquet"), table)
            stat = os.stat(table)
            with cluster(1, "--data", tmp) as (ports, _):
                bodies = []
                for step in range(2):
                    if step:
                        shutil.copyfile(amounts, table)
                        os.utime(table, ns=(stat.st_atime_ns, stat.st_mtime_ns))
                    status, body = None, ""
                    for _ in range(20):  # the compute actors may still be joining
                        status, body = query(ports[1], "SELECT COUNT(*) FROM t")
                        if status != 503:
                            break
                        time.sleep(0.25)
                    self.assertEqual(status, 200, body)
                    bodies.append(body)
                self.assertNotEqual(bodies[0], bodies[1])

    def test_nested_calls_answer_or_get_the_nesting_error(self):
        # macOS gives the compile thread 512 KB, which overflowed at about 137 nested calls (#938);
        # its default sql:max_nesting stops them first.
        sql = "SELECT " + "abs(" * 140 + "1" + ")" * 140 + " AS v"
        with cluster(1, "--data", TABLES) as (ports, nodes):
            status, body = None, ""
            for _ in range(20):  # the compute actors may still be joining
                status, body = query(ports[1], sql)
                if status != 503:
                    break
                time.sleep(0.25)
            if sys.platform == "darwin":
                self.assertEqual(status, 400, body)
                self.assertIn("query nesting is too deep", body)
            else:
                self.assertEqual(status, 200, body)
                self.assertEqual(body.split(), ["v", "1"])
            self.assertIsNone(nodes[0].proc.poll(), f"the node exited: {nodes[0]}")

    def test_every_poller_and_pool_size_serves_a_query(self):
        pollers = re.search(r"--net:poller=name .*one of: ([^(]*)", run("--help").stdout).group(1)
        for poller, threads in itertools.product([p.strip() for p in pollers.split(",")], (1, 3)):
            with self.subTest(poller=poller, threads=threads), \
                    cluster(2, "--data", TABLES, f"--net:poller={poller}", f"--actors:threads={threads}") as (ports, _):
                status, body = None, ""
                for _ in range(20):  # the compute actors may still be joining
                    status, body = query(ports[2], "SELECT COUNT(*) FROM decimals")
                    if status != 503:
                        break
                    time.sleep(0.25)
                self.assertEqual(status, 200, body)
                self.assertIn("256", body)

    def test_two_peers_on_one_loop_serve_a_query(self):
        # With one loop, the nodes to both peers write on it and share its resolver.
        with cluster(3, "--data", TABLES, "--actors:threads=1") as (ports, _):
            status, body = None, ""
            for _ in range(20):  # the compute actors may still be joining
                status, body = query(ports[3], "SELECT COUNT(*) FROM decimals")
                if status != 503:
                    break
                time.sleep(0.25)
            self.assertEqual(status, 200, body)
            self.assertIn("256", body)

    def test_unavailable_poller_lists_the_available_ones(self):
        missing = "kqueue" if sys.platform.startswith("linux") else "epoll"
        r = run(f"--net:poller={missing}", "--node", f"127.0.0.1:{free_port()}:1")
        self.assertEqual(r.returncode, 1, r.stderr)
        self.assertIn("is not available on this platform; available: auto", r.stderr)

    def test_bad_command_lines_fail_with_a_message(self):
        for args, text in (
            (["--bogus"], "Unknown argument: --bogus"),
            (["stray"], "Unknown argument: stray"),
            (["--http-port", "x"], "Invalid value 'x' for --http-port"),
            (["--port", "31337"], "Unknown argument: --port"),
            (["--http-host", "localhost"], "Invalid value 'localhost' for --http-host"),
            (["--actor-host", "x"], "Invalid value 'x' for --actor-host"),
            (["--http-port", "70000"], "Invalid value '70000' for --http-port"),
            (["--node", "127.0.0.1:1"], "Invalid node format"),
            (["--data"], "--data requires a value"),
            (["--config"], "--config requires a value"),
            (["--net:io_threads=2"], "unknown key 'io_threads' in [net]"),
            (["--node", "127.0.0.1:1:1", "--node", "127.0.0.1:2:2", "--node", "127.0.0.1:3:2",
              "--actors:threads=2"], "Cannot add node with id 2"),
        ):
            with self.subTest(args=args):
                r = run(*args)
                self.assertEqual(r.returncode, 1, r.stderr)
                self.assertIn(text, r.stderr)

    def test_bind_failure_is_reported(self):
        with socket.socket(socket.AF_INET6, socket.SOCK_STREAM) as busy:
            busy.bind(("::", 0))
            busy.listen()
            busy_port = busy.getsockname()[1]
            for args in (
                ["--node", f"127.0.0.1:{free_port()}:1", "--http-port", str(busy_port)],
                # The actor port, with a node to a peer.
                ["--node", f"127.0.0.1:{busy_port}:1", "--node", f"127.0.0.1:{free_port()}:2",
                 "--http-port", str(free_port()), "--actors:threads=2"],
            ):
                with self.subTest(args=args):
                    r = run(*args)
                    self.assertEqual(r.returncode, 1, r.stderr)
                    self.assertIn("Cannot listen", r.stderr)

    def test_listen_hosts_bind_the_given_address(self):
        ports = [free_port() for _ in range(2)]
        node = Node("--node", f"127.0.0.1:{ports[0]}:1", "--http-port", str(ports[1]),
                    "--http-host", "127.0.0.1", "--actor-host", "127.0.0.1")
        try:
            self.assertTrue(node.listens(ports[1]) and node.listens(ports[0]), str(node))
            self.assertIn(f"listening on 127.0.0.1:{ports[1]}, 127.0.0.1:{ports[0]}", node.stderr())
        finally:
            node.stop()

    def test_help_lists_every_option(self):
        r = run("--help")
        self.assertEqual(r.returncode, 0)
        for flag in ("--http-port", "--http-host", "--actor-host", "--node-id", "--leader-id", "--node", "--data", "--config"):
            with self.subTest(flag=flag):
                self.assertRegex(r.stdout, rf"(?m)^\s*{flag}(\s|$)")
        self.assertIn("required", r.stdout)
        self.assertIn("--net:poller", r.stdout)
        self.assertIn("--actors:threads", r.stdout)

    def test_unregistered_node_id_exits_with_one(self):
        for args in ([], ["--node", f"127.0.0.1:{free_port()}:2"],
                     ["--node", f"127.0.0.1:{free_port()}:2", "--actors:threads=2"]):
            with self.subTest(args=args):
                r = run(*args)
                self.assertEqual(r.returncode, 1, r.stderr)
                self.assertIn("is not registered", r.stderr)


@unittest.skipIf(QDB is None, "no qdb")
class TestQdbInterrupt(unittest.TestCase):
    """SIGINT cancels the statement that qdb runs and clears the typed lines at the prompt."""

    def test_sigint_cancels_the_running_statement(self):
        data = endless_data(self)
        for mode in ("threaded", "single"):
            with self.subTest(mode=mode):
                proc = start_qdb(self, "--data", data, f"--scheduler:mode={mode}")
                proc.type("SELECT 1 AS a; " + ENDLESS_QUERY + "\n")
                # The endless statement compiles or runs once the first one has returned.
                read_until(proc.stderr, "Returned 1 rows")
                proc.send_signal(signal.SIGINT)
                read_until(proc.stderr, "scheduler cancelled")
                proc.type("SELECT 6 * 7 AS answer;\nexit\n")
                out, err = proc.communicate(timeout=60)
                self.assertEqual(proc.returncode, 0, err)
                self.assertIn("42", out)

    def test_sigint_ends_an_input_file_with_one(self):
        data = endless_data(self)
        path = os.path.join(data, "query.sql")
        with open(path, "w") as f:
            f.write("SELECT 1 AS a;\n" + ENDLESS_QUERY + "\nSELECT 2 AS b;\n")
        proc = start_qdb(self, "--data", data, "-i", path)
        read_until(proc.stderr, "Returned 1 rows")
        proc.send_signal(signal.SIGINT)
        out, err = proc.communicate(timeout=60)
        self.assertEqual(proc.returncode, 1, err)
        self.assertIn("scheduler cancelled", err)
        self.assertNotIn("Returned", err)

    def test_sigint_stops_the_output_to_a_slow_reader(self):
        interrupt_slow_reader(self, "scheduler cancelled", "--data", endless_data(self))

    def test_an_ignored_sigint_stays_ignored(self):
        data = self.enterContext(tempfile.TemporaryDirectory())
        with open(os.path.join(data, "rows.synthetic"), "w") as f:
            f.write("[synthetic]\nrows = 600000000\nrate = 1000000000\ntime = ts\ncolumns = v i64 0 9\n")
        path = os.path.join(data, "query.sql")
        with open(path, "w") as f:
            f.write("SELECT 1 AS a;\nSELECT v FROM rows WHERE v < 0;\n")
        proc = start_qdb(self, "--data", data, "-i", path, sigint=signal.SIG_IGN)
        read_until(proc.stderr, "Returned 1 rows")
        proc.send_signal(signal.SIGINT)
        out, err = proc.communicate(timeout=60)
        self.assertEqual(proc.returncode, 0, err)
        self.assertIn("Returned 0 rows", err)

    def test_sigint_at_the_prompt_clears_the_typed_lines(self):
        proc = start_qdb(self)
        proc.type("SELECT 1 AS a;\nSELECT 2\n")
        # The prompt of a statement's second line.
        read_until(proc.stdout, "  ..> ")
        proc.send_signal(signal.SIGINT)
        read_until(proc.stdout, "qdb> ")
        proc.type("SELECT 6 * 7 AS answer;\nexit\n")
        out, err = proc.communicate(timeout=60)
        self.assertEqual(proc.returncode, 0, err)
        self.assertIn("42", out)


@unittest.skipIf(not CONNECT, "qdb is built without the client library")
class TestQdbConnect(unittest.TestCase):
    """qdb --connect against one node prints its answers as qdb prints them on the same data."""

    @classmethod
    def setUpClass(cls):
        ports, _ = cls.enterClassContext(cluster(1, "--data", TABLES))
        cls.endpoint = f"127.0.0.1:{ports[1]}"
        for _ in range(20):  # the compute actors may still be joining
            if query(ports[1], "SELECT 1")[0] != 503:
                break
            time.sleep(0.25)

    def qdb(self, sql, *args):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "query.sql")
            with open(path, "w") as f:
                f.write(sql)
            return subprocess.run([QDB, "-i", path, *args], capture_output=True, text=True, timeout=60)

    def remote(self, sql, *args):
        return self.qdb(sql, "--connect", self.endpoint, *args)

    def test_answers_print_as_in_local_mode(self):
        for sql in (
            "SELECT id, d9, d38, s, id % 2 = 0 AS even, DATE '2026-01-02' AS day FROM decimals ORDER BY id LIMIT 4",
            "SELECT id, s FROM decimals WHERE id < 0",
            # A DATE aggregate is a DATE [i64].
            "SELECT MAX(DATE '2026-01-02') AS day, MIN(d9) AS d9 FROM decimals",
            "EXPLAIN SELECT id % 7 AS k, SUM(d15) AS total FROM decimals GROUP BY id % 7",
        ):
            for fmt in ("console", "csv"):
                with self.subTest(sql=sql, format=fmt):
                    local = self.qdb(sql, "--data", TABLES, "--format", fmt)
                    remote = self.remote(sql, "--format", fmt)
                    self.assertEqual(remote.returncode, 0, remote.stderr)
                    self.assertEqual(remote.stdout, local.stdout)
                    self.assertEqual(re.sub(r"[\d.e-]+ seconds", "", remote.stderr),
                                     re.sub(r"[\d.e-]+ seconds", "", local.stderr))

    def test_input_without_a_statement_runs_nothing(self):
        r = self.remote("-- no statement\n")
        self.assertEqual((r.returncode, r.stdout, r.stderr), (0, "", ""))

    def test_server_error_exits_with_one(self):
        r = self.remote("SELECT * FROM missing")
        self.assertEqual(r.returncode, 1, r.stderr)
        self.assertIn("Server 400: Error: cannot open table 'missing'", r.stderr)

    def test_local_only_option_is_an_error(self):
        r = self.remote("SELECT 1", "--data", TABLES)
        self.assertEqual(r.returncode, 1, r.stderr)
        self.assertIn("--data cannot be used with --connect", r.stderr)

    def test_timing_prints_the_phases_of_the_server(self):
        r = self.remote("SELECT COUNT(*) FROM decimals", "--timing")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertRegex(r.stderr, r"^Planning: .*\nKernelBuild: .*\nJit: .*\nReturned 1 rows in ")

    def follow(self, sql, count, *args):
        """The first `count` lines that qdb prints for an endless `sql` as it runs; then it is stopped."""
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "query.sql")
            with open(path, "w") as f:
                f.write(sql)
            proc = subprocess.Popen([QDB, "-i", path, *args], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                    text=True)
            # An answer that does not print as it runs gets no line before the kill.
            timer = threading.Timer(30, proc.kill)
            timer.start()
            lines = []
            try:
                for line in proc.stdout:
                    lines.append(line)
                    if len(lines) == count:
                        break
            finally:
                proc.send_signal(signal.SIGINT)
                proc.communicate()
                timer.cancel()
        self.assertEqual(len(lines), count, "".join(lines))
        return lines

    def test_endless_queries_print_as_they_run(self):
        # Two partitions of 1000 rows per second of event time; each second is a window of 2000.
        with tempfile.TemporaryDirectory() as tmp:
            with open(os.path.join(tmp, "endless.synthetic"), "w") as f:
                f.write("[synthetic]\npartitions = 2\nrows = 1000000000000\nrate = 1000\ntime = ts\n"
                        "columns = part partition, v i64 0 999999\n")
            with cluster(1, "--data", tmp) as (ports, _):
                for _ in range(20):  # the compute actors may still be joining
                    if query(ports[1], "SELECT 1")[0] != 503:
                        break
                    time.sleep(0.25)
                remote = ("--connect", f"127.0.0.1:{ports[1]}")
                with self.subTest("hop"):
                    lines = self.follow("SELECT window_start, count(*) AS n FROM HOP(endless, ts, INTERVAL '1' SECOND, "
                                        "INTERVAL '1' SECOND) GROUP BY window_start", 1000, *remote)
                    # The header comes once, with widths that fit the rows after it.
                    self.assertEqual(lines[:2], ["window_start                | n   \n",
                                                 "----------------------------+-----\n"])
                    self.assertTrue(all(re.fullmatch(r"\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.000000Z \| 2000\n", line)
                                        for line in lines[2:]), "".join(lines[:20]))
                # Without HOP only rows come, and they print by time.
                for mode, args in (("local", ("--data", tmp)), ("remote", remote)):
                    with self.subTest(mode):
                        lines = self.follow("SELECT ts, v FROM endless WHERE v = 0", 20, *args)
                        self.assertEqual(lines[:2], ["ts                          | v\n",
                                                     "----------------------------+--\n"])
                        self.assertTrue(all(re.fullmatch(r"\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.\d{6}Z \| 0\n", line)
                                            for line in lines[2:]), "".join(lines))

    def test_sigint_cancels_the_query_on_qdbd(self):
        with cluster(1, "--data", endless_data(self)) as (ports, nodes):
            for _ in range(20):  # the compute actors may still be joining
                if query(ports[1], "SELECT 1")[0] != 503:
                    break
                time.sleep(0.25)
            started = nodes[0].stderr().count("Query: started")
            proc = start_qdb(self, "--connect", f"127.0.0.1:{ports[1]}")
            proc.type(ENDLESS_QUERY + "\n")
            self.assertTrue(wait_for(lambda: nodes[0].stderr().count("Query: started") > started), str(nodes[0]))
            proc.send_signal(signal.SIGINT)
            read_until(proc.stderr, "query cancelled")
            # Before the next statement: qdb closed the connection at once.
            self.assertTrue(wait_for(lambda: "Query: cancelled" in nodes[0].stderr()), str(nodes[0]))
            proc.type("SELECT 6 * 7 AS answer;\nexit\n")
            out, err = proc.communicate(timeout=60)
            self.assertEqual(proc.returncode, 0, err)
            self.assertIn("42", out)

    def test_sigint_stops_the_output_to_a_slow_reader(self):
        with cluster(1, "--data", endless_data(self)) as (ports, _):
            for _ in range(20):  # the compute actors may still be joining
                if query(ports[1], "SELECT 1")[0] != 503:
                    break
                time.sleep(0.25)
            interrupt_slow_reader(self, "query cancelled", "--connect", f"127.0.0.1:{ports[1]}")

    def test_a_closed_stdout_ends_qdb_by_sigpipe_and_cancels_the_query(self):
        data = endless_data(self)
        path = os.path.join(data, "query.sql")
        with open(path, "w") as f:
            f.write(FLOOD_QUERY)
        with cluster(1, "--data", data) as (ports, nodes):
            for _ in range(20):  # the compute actors may still be joining
                if query(ports[1], "SELECT 1")[0] != 503:
                    break
                time.sleep(0.25)
            proc = start_qdb(self, "--connect", f"127.0.0.1:{ports[1]}", "-i", path)
            read_until(proc.stdout, "\n")
            proc.stdout.close()  # as `| head -n 1` does
            proc.communicate(timeout=20)
            self.assertEqual(proc.returncode, -signal.SIGPIPE)
            self.assertTrue(wait_for(lambda: "Query: cancelled" in nodes[0].stderr()), str(nodes[0]))

    def test_a_long_answer_needs_few_descriptors(self):
        # Each batch that came at once kept a descriptor open, so the result once ended at the limit.
        data = self.enterContext(tempfile.TemporaryDirectory())
        with open(os.path.join(data, "big.synthetic"), "w") as f:
            f.write("[synthetic]\nrows = 20000000\nrate = 1000000000\ntime = ts\ncolumns = v i64 0 9\n")
        with cluster(1, "--data", data) as (ports, _):
            for _ in range(20):  # the compute actors may still be joining
                if query(ports[1], "SELECT 1")[0] != 503:
                    break
                time.sleep(0.25)
            path = os.path.join(data, "query.sql")
            with open(path, "w") as f:
                f.write("SELECT v FROM big;")
            r = subprocess.run([QDB, "--connect", f"127.0.0.1:{ports[1]}", "-i", path, "--format", "csv"],
                               stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True, timeout=60,
                               preexec_fn=lambda: resource.setrlimit(resource.RLIMIT_NOFILE, (64, 64)))
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn("Returned 20000000 rows", r.stderr)

    def test_refused_endpoint_is_passed_over(self):
        r = self.qdb("SELECT COUNT(*) AS n FROM decimals", "--connect", f"127.0.0.1:{free_port()},{self.endpoint}",
                     "--format", "csv")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout, "n\n256\n")


if __name__ == "__main__":
    unittest.main()
