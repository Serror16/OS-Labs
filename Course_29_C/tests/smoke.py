"""Integration check against the C server, C client, and ZeroMQ protocol."""

import os
import socket
import sqlite3
import subprocess
import sys
import tempfile
import time
from contextlib import closing
from pathlib import Path

import zmq


ROOT = Path(__file__).resolve().parents[1]
BUILD = Path(os.environ.get("COURSE29_BUILD_DIR", ROOT / "build"))
SERVER = BUILD / ("messenger_server.exe" if os.name == "nt" else "messenger_server")
CLIENT = BUILD / ("messenger_client.exe" if os.name == "nt" else "messenger_client")


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def receive(sock, expected, timeout_ms=4000):
    if not sock.poll(timeout_ms, zmq.POLLIN):
        raise AssertionError(f"Timed out waiting for {expected}")
    frames = [part.decode("utf-8") for part in sock.recv_multipart()]
    assert frames[0] == expected, frames
    return frames


def open_client(context, endpoint, login):
    client = context.socket(zmq.DEALER)
    client.linger = 0
    client.connect(endpoint)
    client.send_multipart([b"HELLO", login.encode()])
    receive(client, "HELLO_OK")
    return client


def schedule(sender, recipient, body, delay_ms):
    due = int(time.time() * 1000) + delay_ms
    sender.send_multipart([b"SCHEDULE", recipient.encode(), str(due).encode(), body.encode()])
    assert "Saved message" in receive(sender, "OK")[1]


def expect_message(recipient, sender, body):
    frames = receive(recipient, "MESSAGE")
    assert frames[2] == sender and frames[4] == body, frames
    recipient.send_multipart([b"ACK", frames[1].encode()])
    return int(frames[1])


def start_server(endpoint, db, env):
    process = subprocess.Popen(
        [str(SERVER), "--bind", endpoint, "--db", str(db)],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        env=env,
    )
    line = process.stdout.readline()
    if "Server listening" not in line:
        raise AssertionError(f"Server did not start: {line} {process.stderr.read()}")
    return process


def stop_server(process):
    process.terminate()
    try:
        process.communicate(timeout=5)
    except subprocess.TimeoutExpired:
        process.kill()
        process.communicate()


def main():
    assert SERVER.exists(), f"Build the CMake project first: {SERVER}"
    env = os.environ.copy()
    if os.name == "nt":
        env["PATH"] = r"C:\msys64\ucrt64\bin;" + env.get("PATH", "")
    with tempfile.TemporaryDirectory() as temp_dir:
        db = Path(temp_dir) / "messages.sqlite3"
        endpoint = f"tcp://127.0.0.1:{free_port()}"
        context = zmq.Context()
        server = start_server(endpoint, db, env)
        try:
            alice = open_client(context, endpoint, "alice")
            bob = open_client(context, endpoint, "bob")

            alice.send_multipart([b"SEND", b"bob", b"instant"])
            receive(alice, "OK")
            expect_message(bob, "alice", "instant")

            schedule(alice, "bob", "after sender exits", 900)
            alice.send_multipart([b"BYE"])
            receive(alice, "OK")
            alice.close()
            expect_message(bob, "alice", "after sender exits")

            alice = open_client(context, endpoint, "alice")
            schedule(alice, "alice", "note to self", 700)
            alice.send_multipart([b"BYE"])
            receive(alice, "OK")
            alice.close()
            time.sleep(0.9)
            alice = open_client(context, endpoint, "alice")
            expect_message(alice, "alice", "note to self")

            schedule(alice, "bob", "offline recipient", 700)
            bob.send_multipart([b"BYE"])
            receive(bob, "OK")
            bob.close()
            time.sleep(0.9)
            bob = open_client(context, endpoint, "bob")
            expect_message(bob, "alice", "offline recipient")

            schedule(alice, "alice", "after restart", 1200)
            alice.close()
            bob.close()
            stop_server(server)
            server = start_server(endpoint, db, env)
            alice = open_client(context, endpoint, "alice")
            expect_message(alice, "alice", "after restart")
            alice.close()

            deadline = time.monotonic() + 4
            while True:
                with closing(sqlite3.connect(db)) as connection:
                    rows = connection.execute(
                        "SELECT body, acked_at_ms FROM messages ORDER BY id"
                    ).fetchall()
                if len(rows) == 5 and all(acked is not None for _, acked in rows):
                    break
                if time.monotonic() >= deadline:
                    raise AssertionError(rows)
                time.sleep(0.05)
            assert len(rows) == 5, rows

            bob = open_client(context, endpoint, "bob")
            client = subprocess.Popen(
                [str(CLIENT), "--connect", endpoint, "--login", "carol"],
                stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                text=True, encoding="utf-8", errors="replace", env=env,
            )
            try:
                client.stdin.write("send bob from C client\n")
                client.stdin.flush()
                expect_message(bob, "carol", "from C client")
                bob.send_multipart([b"SEND", b"carol", b"to C client"])
                receive(bob, "OK")
                deadline = time.monotonic() + 4
                while time.monotonic() < deadline:
                    with closing(sqlite3.connect(db)) as connection:
                        acknowledged = connection.execute(
                            "SELECT acked_at_ms FROM messages WHERE body = 'to C client'"
                        ).fetchone()
                    if acknowledged and acknowledged[0] is not None:
                        break
                    time.sleep(0.05)
                else:
                    raise AssertionError("C client did not acknowledge incoming message")
                client.stdin.write("quit\n")
                client.stdin.flush()
                output, errors = client.communicate(timeout=5)
                assert client.returncode == 0, errors
                assert "to C client" in output, output
            finally:
                if client.poll() is None:
                    client.kill()
                    client.communicate()
                bob.close()

            print("PASS: immediate, delayed, self, offline, restart, ACK, C client")
        finally:
            stop_server(server)
            context.term()


if __name__ == "__main__":
    try:
        main()
    except Exception as error:
        print(f"FAIL: {error}", file=sys.stderr)
        raise
