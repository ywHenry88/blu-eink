"""Respond to Blu-Eink discovery on the local IPv4 broadcast domain."""
import ipaddress
import socket
import struct
import threading

PORT = 50505
MAGIC = b"BEK1"
QUERY = struct.Struct("!4sI")
OFFER = struct.Struct("!4sIHI")


def offer(data, http_port, published):
    if len(data) != QUERY.size or not data.startswith(MAGIC):
        return None
    _, nonce = QUERY.unpack(data)
    return OFFER.pack(MAGIC, nonce, http_port, published)


def start_discovery(http_port, publication_time):
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.bind(("", PORT))
    except OSError as exc:
        sock.close()
        print(f"Discovery unavailable on UDP {PORT}: {exc}", flush=True)
        return False

    def respond():
        while True:
            try:
                data, peer = sock.recvfrom(64)
                if not ipaddress.ip_address(peer[0]).is_private:
                    continue
                if len(data) != QUERY.size or not data.startswith(MAGIC):
                    continue
                sock.sendto(offer(data, http_port, publication_time()), peer)
            except (OSError, ValueError, struct.error) as exc:
                print(f"Discovery error: {exc}", flush=True)

    threading.Thread(target=respond, name="studio-discovery", daemon=True).start()
    return True
