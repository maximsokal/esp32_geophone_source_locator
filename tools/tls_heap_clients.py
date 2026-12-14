"""Paired HTTPS workload for the loopback ESP-EMU instance only."""
import http.client
import socket
import ssl
import sys
from contextlib import closing
from pathlib import Path


def main(root: Path) -> None:
    endpoint = ("127.0.0.1", 18443)
    hostname = "geolocator.local"
    trust = ssl.create_default_context(cafile=str(root / "ca.crt"))

    def session():
        client = http.client.HTTPSConnection(hostname, endpoint[1], timeout=15, context=trust)
        client._create_connection = lambda addr, timeout, source_address: socket.create_connection(endpoint, timeout)
        client.connect()
        return closing(client)

    def fetch(client):
        client.request("GET", "/api/status")
        response = client.getresponse()
        response.read()
        if response.status != 200:
            raise RuntimeError(f"GET status failed with {response.status}")
        return response.status

    with (root / "paired.log").open("w", encoding="utf-8") as log:
        with session() as first:
            print("a", fetch(first), file=log, flush=True)
            with session() as second:
                print("b", fetch(second), file=log, flush=True)
                print("repeat", fetch(first), fetch(second), file=log, flush=True)
        socket.create_connection(endpoint, 10).close()
        try:
            with ssl.create_default_context().wrap_socket(
                socket.create_connection(endpoint, 15), server_hostname=hostname
            ):
                raise RuntimeError("System trust unexpectedly accepted the emulator certificate")
        except ssl.SSLCertVerificationError:
            print("rejected untrusted", file=log, flush=True)
        with session() as recovery:
            print("recovery", fetch(recovery), file=log, flush=True)


if __name__ == "__main__":
    main(Path(sys.argv[1]))
