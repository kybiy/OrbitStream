// OrbitStream R8.1 - rendezvous relay (Cloudflare Worker + KV). Stores two short public tokens per room for 3 minutes.
// It never sees keys, passwords, pairing codes or media. Routes (room = 6-16 chars A-Z0-9):
//   PUT /r/ROOM          body = Host offer token (OSO1-...)      GET /r/ROOM          -> offer
//   PUT /r/ROOM/answer   body = Client answer token (OSA1-...)   GET /r/ROOM/answer   -> answer
//   DELETE /r/ROOM       removes both
const TTL_SECONDS = 180;
const MAX_BODY = 600;

function text(body, status) {
  return new Response(body, { status, headers: { "content-type": "text/plain; charset=utf-8", "cache-control": "no-store" } });
}

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    const m = /^\/r\/([A-Z0-9]{6,16})(\/answer)?$/.exec(url.pathname);
    if (!m) return text("not found", 404);
    const room = m[1];
    const isAnswer = !!m[2];
    const key = `${room}${isAnswer ? ":a" : ":o"}`;

    if (request.method === "GET") {
      const v = await env.ROOMS.get(key);
      return v ? text(v, 200) : text("empty", 404);
    }
    if (request.method === "PUT") {
      const body = (await request.text()).trim();
      const ok = isAnswer ? /^OSA1-[A-Za-z0-9_-]{10,500}$/.test(body) : /^OSO1-[A-Za-z0-9_-]{10,500}$/.test(body);
      if (!ok || body.length > MAX_BODY) return text("bad token", 400);
      // R8.1: the Host keeps one persistent room and republishes there (refresh and after each session).
      await env.ROOMS.put(key, body, { expirationTtl: TTL_SECONDS });
      return text("ok", 200);
    }
    if (request.method === "DELETE") {
      await env.ROOMS.delete(`${room}:o`);
      await env.ROOMS.delete(`${room}:a`);
      return text("ok", 200);
    }
    return text("method not allowed", 405);
  },
};
