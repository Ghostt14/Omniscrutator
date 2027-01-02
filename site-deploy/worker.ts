// Serves Switchblade's static site (dist/) under /switchblade on dev.anoma.ly and anoma.ly.
// Every host other than anoma.ly returns X-Robots-Tag: noindex, nofollow so previews are never indexed.
const BASE = "/switchblade";
const PRODUCTION_HOST = "anoma.ly";

// Types the asset server doesn't know. A launcher served as anything else won't stream or compress.
const TYPES: Record<string, string> = {
  wasm: "application/wasm",
  wgsl: "text/plain; charset=utf-8",
};

interface Env {
  ASSETS: { fetch(request: Request): Promise<Response> };
}

function stripBase(pathname: string): string | undefined {
  if (pathname === BASE || pathname === `${BASE}/`) return "/";
  if (pathname.startsWith(`${BASE}/`)) return pathname.slice(BASE.length);
  return undefined;
}

function secure(headers: Headers): void {
  headers.set("Strict-Transport-Security", "max-age=31536000");
  headers.set("X-Content-Type-Options", "nosniff");
  headers.set("Referrer-Policy", "strict-origin-when-cross-origin");
}

async function respond(request: Request, env: Env): Promise<Response> {
  const url = new URL(request.url);
  if (url.pathname === BASE) {
    return new Response(null, { status: 301, headers: { Location: `${BASE}/${url.search}` } });
  }
  const path = stripBase(url.pathname);
  if (path === undefined || path === "/README.md") return new Response("Not found", { status: 404 });
  if (request.method !== "GET" && request.method !== "HEAD") {
    return new Response("Method not allowed", { status: 405, headers: { Allow: "GET, HEAD" } });
  }
  const assetUrl = new URL(url);
  assetUrl.pathname = path;
  const response = await env.ASSETS.fetch(new Request(assetUrl, request));
  const headers = new Headers(response.headers);
  const location = headers.get("Location");
  if (location && location.startsWith("/")) headers.set("Location", BASE + location);
  const type = TYPES[path.slice(path.lastIndexOf(".") + 1)];
  if (type && response.ok) headers.set("Content-Type", type);
  if (path === "/" || /\.(html|txt|md|xml|webmanifest)$/.test(path)) {
    headers.set("Cache-Control", "public, max-age=0, must-revalidate");
  } else {
    headers.set("Cache-Control", "public, max-age=300, stale-while-revalidate=3600");
  }
  secure(headers);
  return new Response(request.method === "HEAD" ? null : response.body, {
    status: response.status,
    statusText: response.statusText,
    headers,
  });
}

export default {
  async fetch(request: Request, env: Env): Promise<Response> {
    const response = await respond(request, env);
    if (new URL(request.url).hostname === PRODUCTION_HOST) return response;
    const headers = new Headers(response.headers);
    headers.set("X-Robots-Tag", "noindex, nofollow");
    return new Response(response.body, {
      status: response.status,
      statusText: response.statusText,
      headers,
    });
  },
};
