"""Measure scheduled delivery delay on one machine (not a network benchmark)."""

import json
import math
import os
import statistics
import tempfile
import time
from pathlib import Path

import zmq

from smoke import ROOT, SERVER, free_port, open_client, receive, start_server, stop_server


def main():
    assert SERVER.exists()
    env = os.environ.copy()
    if os.name == "nt":
        env["PATH"] = r"C:\msys64\ucrt64\bin;" + env.get("PATH", "")
    endpoint = f"tcp://127.0.0.1:{free_port()}"
    with tempfile.TemporaryDirectory() as temp_dir:
        context = zmq.Context()
        server = start_server(endpoint, Path(temp_dir) / "benchmark.sqlite3", env)
        try:
            client = open_client(context, endpoint, "benchmark")
            count = 30
            due_offset_ms = 250
            delays = []
            for index in range(count):
                due = int(time.time() * 1000) + due_offset_ms
                client.send_multipart([
                    b"SCHEDULE", b"benchmark", str(due).encode(),
                    f"sample-{index}".encode(),
                ])
                receive(client, "OK")
                frames = receive(client, "MESSAGE")
                assert frames[4] == f"sample-{index}", frames
                delays.append(int(time.time() * 1000) - int(frames[3]))
                client.send_multipart([b"ACK", frames[1].encode()])
            client.close()
            delays.sort()
            result = {
                "sample_count": count,
                "due_offset_ms": due_offset_ms,
                "method": "sequential independent delivery deadlines",
                "transport": "ZeroMQ TCP loopback",
                "poll_interval_ms": 100,
                "min_delay_ms": delays[0],
                "median_delay_ms": statistics.median(delays),
                "p95_delay_ms": delays[math.ceil(0.95 * count) - 1],
                "max_delay_ms": delays[-1],
                "delays_ms": delays,
            }
            output = ROOT / "report" / "measurements.json"
            output.parent.mkdir(exist_ok=True)
            output.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
            print(json.dumps({key: value for key, value in result.items() if key != "delays_ms"}, indent=2))
        finally:
            stop_server(server)
            context.term()


if __name__ == "__main__":
    main()
