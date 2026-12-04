// A meeting point for an SC64 Link and the players of its room. Everyone connects out to
// here over a WebSocket, so nobody opens a port at home; the Link gets a room code and the
// others come in with it. Nothing is kept, and what passes through is not looked at.
//
//   wss://<host>/host           the Link: opens a room, is told its code
//   wss://<host>/join/<code>    a player: enters it (up to three)
//
// The relay's own words are text (JSON), the first being who you are here: {"relay":"room",
// "code"} for the Link, {"relay":"hello","player"} for a player. It says them again to
// whoever sends "?" (some WebSocket clients lose what arrives with the handshake). To "turn"
// it answers {"relay":"turn","server","username","credential"}: a pass, good for some hours,
// to a TURN server, where the Link and a player can meet over UDP by a shorter way than this
// room (a room can live a continent away from both); without the two secrets below, the
// answer has no pass and everything keeps coming through here. What the room carries is binary. A player's
// message reaches the Link with one byte in front, the player's number (1 to 3); the Link
// puts that byte in front of what it sends, and the player gets the rest.
//
// One Durable Object per code, asleep between messages. A room ends when its Link leaves.
//
// Secrets (wrangler secret put): TURN_KEY_ID and TURN_KEY_TOKEN, a Cloudflare Realtime TURN key;
// GOOGLE_CLIENT_ID and GOOGLE_CLIENT_SECRET for the save copies in Google Drive (see drive below).
// ponytail: one pass per connection is the only limit on who gets one; a room costs nothing
// to open, so somebody set on it can collect passes. Rate-limit by address if that happens.
const LETTERS = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";       // no I, O, 0 or 1: read aloud, typed on a TV
const BIGGEST = 20000;                                    // bytes in one message

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    if (url.pathname === "/") return new Response("SC64 Link relay\n");
    if (url.pathname === "/drive/code" || url.pathname === "/drive/token") return drive(url.pathname, request, env);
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

// The Link keeps copies of game saves in its owner's Google Drive (firmware/src/drive.cpp).
// Google's sign-in for devices wants the app's client id and secret with every request for a
// token; they live here (secrets GOOGLE_CLIENT_ID and GOOGLE_CLIENT_SECRET, an OAuth client of
// the type "TVs and Limited Input devices"), and the Link asks through these two doors:
//
//   POST /drive/code                      a code for the owner to type at Google's page
//   POST /drive/token  device_code=...    has the owner done it? the tokens, once they have
//   POST /drive/token  refresh_token=...  a new access token
//
// What Google answers is passed on as it is, and nothing is kept. The saves themselves go
// from the Link straight to Google.
async function drive(path, request, env) {
  if (request.method !== "POST") return new Response("POST\n", { status: 405 });
  if (!env.GOOGLE_CLIENT_ID) return Response.json({ error: "not_configured" }, { status: 501 });
  const said = new URLSearchParams(await request.text());
  const form = new URLSearchParams({ client_id: env.GOOGLE_CLIENT_ID });
  let to = "https://oauth2.googleapis.com/device/code";
  if (path === "/drive/code") {
    form.set("scope", "https://www.googleapis.com/auth/drive.file");        // only the files the Link itself makes
  } else {
    to = "https://oauth2.googleapis.com/token";
    form.set("client_secret", env.GOOGLE_CLIENT_SECRET);
    if (said.get("refresh_token")) {
      form.set("grant_type", "refresh_token");
      form.set("refresh_token", said.get("refresh_token"));
    } else {
      form.set("grant_type", "urn:ietf:params:oauth:grant-type:device_code");
      form.set("device_code", said.get("device_code") || "");
    }
  }
  const answer = await fetch(to, { method: "POST", headers: { "Content-Type": "application/x-www-form-urlencoded" }, body: form });
  return new Response(answer.body, { status: answer.status, headers: { "Content-Type": "application/json" } });
}

export class Room {
  constructor(state, env) {
    this.state = state;
    this.env = env;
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
    pair[1].serializeAttachment({ code });
    pair[1].send(this.hello(pair[1]));
    if (seat) host.send(JSON.stringify({ relay: "joined", player: seat }));
    return new Response(null, { status: 101, webSocket: pair[0] });
  }

  hello(who) {
    const seat = Number(this.state.getTags(who)[0]);
    return JSON.stringify(seat ? { relay: "hello", player: seat } : { relay: "room", code: who.deserializeAttachment().code });
  }

  webSocketMessage(from, message) {
    if (typeof message === "string") {
      if (message === "?") from.send(this.hello(from));
      if (message === "turn") return this.turn(from);
      return;
    }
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

  async turn(who) {
    const pass = { relay: "turn" };
    const kept = who.deserializeAttachment();
    if (this.env.TURN_KEY_ID && !kept.turn) {
      who.serializeAttachment({ ...kept, turn: true });
      const answer = await fetch(`https://rtc.live.cloudflare.com/v1/turn/keys/${this.env.TURN_KEY_ID}/credentials/generate-ice-servers`, {
        method: "POST",
        headers: { Authorization: `Bearer ${this.env.TURN_KEY_TOKEN}`, "Content-Type": "application/json" },
        body: JSON.stringify({ ttl: 6 * 3600 }),
      }).catch(() => null);
      const server = answer?.ok ? (await answer.json()).iceServers?.find((s) => s.username) : null;
      if (server) Object.assign(pass, { server: "turn.cloudflare.com:3478", username: server.username, credential: server.credential });
    }
    try {
      who.send(JSON.stringify(pass));
    } catch {}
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
