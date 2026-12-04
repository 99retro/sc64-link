"""Check a relay: a room, a player in and out, bytes both ways, the wrong doors.

    uv run --with websocket-client relay/check.py [ws://127.0.0.1:8799]
"""
import json, sys
import websocket

URL = sys.argv[1] if len(sys.argv) > 1 else "ws://127.0.0.1:8799"

def refused(path):
    try:
        websocket.create_connection(URL + path, timeout=10).close()
    except websocket.WebSocketBadStatusException as e:
        return e.status_code

host = websocket.create_connection(URL + "/host", timeout=10)
code = json.loads(host.recv())
assert code["relay"] == "room" and len(code["code"]) == 6, code
code = code["code"]
assert refused("/join/ZZZZZZ") == 404, "a room nobody opened"
assert refused("/join/abc") == 404, "a code of the wrong length"

player = websocket.create_connection(URL + "/join/" + code.lower(), timeout=10)        # any case
assert json.loads(player.recv()) == {"relay": "hello", "player": 1}
assert json.loads(host.recv()) == {"relay": "joined", "player": 1}
player.send_binary(b"uhello")
assert host.recv() == b"\x01uhello"
host.send_binary(b"\x01tworld")
assert player.recv() == b"tworld"
host.send_binary(b"\x02nobody there")                                                  # dropped, not an error
host.send_binary(b"\x01" + bytes(19000))
assert len(player.recv()) == 19000
player.send("ping")
assert player.recv() == "pong"
player.send("?")
assert json.loads(player.recv()) == {"relay": "hello", "player": 1}
host.send("?")
assert json.loads(host.recv()) == {"relay": "room", "code": code}

others = [websocket.create_connection(URL + "/join/" + code, timeout=10) for _ in range(2)]
assert [json.loads(o.recv())["player"] for o in others] == [2, 3]
assert [json.loads(host.recv())["player"] for _ in others] == [2, 3]
assert refused("/join/" + code) == 409, "a fourth player"
others[0].close()
assert json.loads(host.recv()) == {"relay": "left", "player": 2}
again = websocket.create_connection(URL + "/join/" + code, timeout=10)
assert json.loads(again.recv())["player"] == 2 and json.loads(host.recv())["player"] == 2, "the free seat"

host.close()
try:
    assert player.recv() in ("", None)
except websocket.WebSocketConnectionClosedException:
    pass
assert refused("/join/" + code) == 404, "the room ended with its Link"
print("relay ok: room", code)
