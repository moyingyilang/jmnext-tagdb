/**
 * JMNeXt 标签贡献包收件箱（Cloudflare Worker）
 *
 * 职责刻意很小：
 *  1. 校验大小 / 内容类型 / sha256
 *  2. 每 IP 每日限额（KV）
 *  3. 去重后写入私有 GitHub 仓库（GitHub Contents API）
 *
 * 不解析包内容、不存数据库、不返回上传者信息。
 * 部署密钥（GH_TOKEN）只存在 Worker secret，客户端永远拿不到。
 */

function json(body, status = 200) {
  return new Response(JSON.stringify(body), {
    status,
    headers: { "content-type": "application/json; charset=utf-8" },
  });
}

const today = () => new Date().toISOString().slice(0, 10);

async function sha256Hex(buf) {
  const d = await crypto.subtle.digest("SHA-256", buf);
  return [...new Uint8Array(d)].map((b) => b.toString(16).padStart(2, "0")).join("");
}

function b64(buf) {
  let s = "";
  const bytes = new Uint8Array(buf);
  for (let i = 0; i < bytes.length; i++) s += String.fromCharCode(bytes[i]);
  return btoa(s);
}

export default {
  async fetch(req, env) {
    const url = new URL(req.url);

    if (req.method === "GET" && url.pathname === "/health") {
      return json({ ok: true, service: "jmnext-tag-inbox" });
    }
    if (req.method !== "POST" || url.pathname !== "/v1/upload") {
      return json({ ok: false, error: "not_found" }, 404);
    }

    const maxBytes = Number(env.MAX_BYTES || 4194304);
    if (req.headers.get("content-type") !== "application/gzip") {
      return json({ ok: false, error: "bad_content_type" }, 415);
    }

    const ip = req.headers.get("cf-connecting-ip") || "unknown";
    const key = `rate:${ip}:${today()}`;
    const used = Number((await env.INBOX_KV.get(key)) || 0);
    const limit = Number(env.DAILY_LIMIT || 10);
    if (used >= limit) return json({ ok: false, error: "daily_limit" }, 429);

    const body = await req.arrayBuffer();
    if (body.byteLength > maxBytes) {
      return json({ ok: false, error: "too_large", maxBytes }, 413);
    }

    // 随机去重码（客户端生成，不是设备指纹）：用于限制同一客户端的上传频率
    const clientCode = (req.headers.get("x-client-code") || "").slice(0, 64);
    if (clientCode) {
      const ck = `client:${clientCode}`;
      const last = Number((await env.INBOX_KV.get(ck)) || 0);
      if (Date.now() - last < 30 * 60 * 1000) {
        return json({ ok: false, error: "client_rate_limited" }, 429);
      }
    }

    const digest = await sha256Hex(body);
    if (await env.INBOX_KV.get(`seen:${digest}`)) {
      return json({ ok: false, error: "duplicate", sha256: digest }, 409);
    }

    const path = `${env.INBOX_PREFIX}/${today()}/${digest}.jsonl.gz`;
    const gh = await fetch(
      `https://api.github.com/repos/${env.GH_OWNER}/${env.GH_REPO}/contents/${path}`,
      {
        method: "PUT",
        headers: {
          authorization: `Bearer ${env.GH_TOKEN}`,
          accept: "application/vnd.github+json",
          "user-agent": "jmnext-tag-inbox",
          "content-type": "application/json",
        },
        body: JSON.stringify({
          message: `inbox: ${digest.slice(0, 12)} (${body.byteLength}B)`,
          content: b64(body),
        }),
      },
    );
    if (!gh.ok) {
      return json(
        { ok: false, error: "upstream_failed", status: gh.status, detail: (await gh.text()).slice(0, 300) },
        502,
      );
    }

    // 落盘成功才记账，失败不占额度
    await env.INBOX_KV.put(key, String(used + 1), { expirationTtl: 172800 });
    await env.INBOX_KV.put(`seen:${digest}`, "1");
    if (clientCode) await env.INBOX_KV.put(`client:${clientCode}`, String(Date.now()));
    return json({ ok: true, sha256: digest, path });
  },
};
