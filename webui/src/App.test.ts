import { afterEach, describe, expect, test } from "bun:test";
import {
  flushSync,
  mount,
  unmount,
} from "../node_modules/svelte/src/index-client.js";
import App from "./App.svelte";
import { getCoreConfig, setAuthErrorHandler } from "./lib/api";

const originalFetch = globalThis.fetch;

function jsonResponse(body: unknown, status = 200): Response {
  return new Response(JSON.stringify(body), {
    status,
    headers: { "Content-Type": "application/json" },
  });
}

function buttonByLabel(
  root: ParentNode,
  label: string,
): HTMLButtonElement | undefined {
  return [...root.querySelectorAll("button")].find(
    (button) => button.textContent?.replace(/\s+/g, " ").trim() === label,
  ) as HTMLButtonElement | undefined;
}

async function waitFor<T>(
  lookup: () => T | null | undefined | false,
  timeoutMs = 2000,
): Promise<T> {
  const started = Date.now();
  while (Date.now() - started < timeoutMs) {
    const value = lookup();
    if (value) {
      return value;
    }
    await Bun.sleep(10);
  }
  throw new Error("Timed out waiting for condition");
}

afterEach(() => {
  globalThis.fetch = originalFetch;
  setAuthErrorHandler(null);
  document.body.replaceChildren();
});

describe("App", () => {
  test("shows connection error with Retry when auth status fails, then recovers", async () => {
    let authCalls = 0;
    let versionCalls = 0;

    globalThis.fetch = async (input: RequestInfo | URL) => {
      const url = String(input instanceof Request ? input.url : input);
      if (url.includes("/api/v1/auth/status")) {
        authCalls += 1;
        if (authCalls === 1) {
          return jsonResponse({ error: "auth_unavailable" }, 503);
        }
        return jsonResponse({ paired: true, authenticated: false });
      }
      if (url.includes("/api/v1/system/version")) {
        versionCalls += 1;
        return jsonResponse({
          chime_version: "1.2.3",
          os_version: "2026.05",
          config_version: "7",
        });
      }
      return jsonResponse({ error: `unexpected ${url}` }, 404);
    };

    const target = document.createElement("div");
    document.body.append(target);
    const app = mount(App, { target, intro: false });
    flushSync();

    const retry = await waitFor(() => buttonByLabel(target, "Retry"));
    expect(target.textContent).toContain("Connection error");
    expect(target.textContent).toContain(
      "Authentication service is temporarily unavailable.",
    );
    expect(versionCalls).toBe(1);
    expect(target.textContent).toContain("Chime 1.2.3");

    retry.click();
    flushSync();

    await waitFor(() => buttonByLabel(target, "Sign in"));
    expect(authCalls).toBe(2);

    unmount(app);
  });

  test("returns to login with session-expired copy on 401 and clears auth handler on unmount", async () => {
    globalThis.fetch = async (input: RequestInfo | URL) => {
      const url = String(input instanceof Request ? input.url : input);
      if (url.includes("/api/v1/auth/status")) {
        return jsonResponse({ paired: true, authenticated: true });
      }
      if (url.includes("/api/v1/system/version")) {
        return jsonResponse({
          chime_version: "1.2.3",
          os_version: "2026.05",
          config_version: "7",
        });
      }
      if (url.includes("/api/v1/config/core")) {
        return jsonResponse({ error: "unauthorized" }, 401);
      }
      return jsonResponse({ error: `unexpected ${url}` }, 404);
    };

    const target = document.createElement("div");
    document.body.append(target);
    const app = mount(App, { target, intro: false });
    flushSync();

    await waitFor(() => buttonByLabel(target, "Sign in"));
    expect(target.textContent).toContain(
      "Your session expired. Sign in again.",
    );

    unmount(app);

    await expect(getCoreConfig()).rejects.toMatchObject({ status: 401 });
    expect(target.innerHTML).toBe("");
  });
});
