// A meeting point for an SC64 Link and the players of its room. Everyone connects out to
// here over a WebSocket, so nobody opens a port at home; the Link gets a room code and the
// others come in with it. Nothing is kept, and what passes through is not looked at.
//
//   wss://<host>/host           the Link: opens a room, is told its code
//   wss://<host>/join/<code>    a player: enters it (up to three)
//
// The relay's own words are text (JSON), the first being who you are here: {"relay":"room",
// "code"} for the Link, {"relay":"hello","player"} for a player. It says them again to
// whoever sends "?" (some WebSocket clients lose what arrives with the handshake). What the
// room carries is binary. A player's
// message reaches the Link with one byte in front, the player's number (1 to 3); the Link
// puts that byte in front of what it sends, and the player gets the rest.
//
// One Durable Object per code, asleep between messages. A room ends when its Link leaves.
const LETTERS = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";       // no I, O, 0 or 1: read aloud, typed on a TV
const BIGGEST = 20000;                                    // bytes in one message

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    if (url.pathname === "/") return new Response("SC64 Link relay\n");
    if (request.headers.get("Upgrade") !== "websocket") return new Response("expected a WebSocket\n", { status: 426 });
    const enter = (role, code) => env.ROOMS.get(env.ROOMS.idFromName(code)).fetch(`https://room/${role}/${code}`, request);
    if (url.pathname === "/host") {
      for (let tries = 0; tries < 4; tries++) {           // a code somebody already holds: another one
        const pick = crypto.getRandomValues(new Uint8Array(6));
        const answer = await enter("host", Array.from(pick, (n) => LETTERS[n % 32]).join(""));
        if (answer.status !== 409) return answer;
      }
      return new Response("no free room code\n", { status: 503 });
    }
    const join = url.pathname.match(/^\/join\/([A-Za-z0-9]{6})$/);
    return join ? enter("join", join[1].toUpperCase()) : new Response("not found\n", { status: 404 });
  },
};

export class Room {
  constructor(state) {
    this.state = state;
    state.setWebSocketAutoResponse(new WebSocketRequestResponsePair("ping", "pong"));       // keep-alives do not wake the room
  }

  seat(n) {
    return this.state.getWebSockets(String(n))[0];
  }

  async fetch(request) {
    const [, role, code] = new URL(request.url).pathname.split("/");
    const host = this.seat(0);
    let seat = 0;
    if (role === "host") {
      if (host) return new Response("taken\n", { status: 409 });
    } else {
      if (!host) return new Response("no such room\n", { status: 404 });
      seat = [1, 2, 3].find((n) => !this.seat(n));
      if (!seat) return new Response("the room is full\n", { status: 409 });
    }
    const pair = new WebSocketPair();
    this.state.acceptWebSocket(pair[1], [String(seat)]);
    pair[1].serializeAttachment(code);
    pair[1].send(this.hello(pair[1]));
    if (seat) host.send(JSON.stringify({ relay: "joined", player: seat }));
    return new Response(null, { status: 101, webSocket: pair[0] });
  }

  hello(who) {
    const seat = Number(this.state.getTags(who)[0]);
    return JSON.stringify(seat ? { relay: "hello", player: seat } : { relay: "room", code: who.deserializeAttachment() });
  }

  webSocketMessage(from, message) {
    if (typeof message === "string") return message === "?" ? from.send(this.hello(from)) : undefined;
    if (message.byteLength > BIGGEST) return from.close(1009, "too big");
    const seat = Number(this.state.getTags(from)[0]);
    if (seat) {
      const out = new Uint8Array(message.byteLength + 1);
      out[0] = seat;
      out.set(new Uint8Array(message), 1);
      this.seat(0)?.send(out);
    } else if (message.byteLength) {
      this.seat(new Uint8Array(message, 0, 1)[0] || -1)?.send(message.slice(1));
    }
  }

  webSocketClose(from) {
    this.left(from);
  }

  webSocketError(from) {
    this.left(from);
  }

  left(from) {
    const seat = Number(this.state.getTags(from)[0]);
    try {
      from.close(1000, "bye");
    } catch {}
    if (seat) return this.seat(0)?.send(JSON.stringify({ relay: "left", player: seat }));
    for (const player of this.state.getWebSockets()) {
      if (player !== from) player.close(4000, "the Link left the room");
    }
  }
}
