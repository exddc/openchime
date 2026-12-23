import { afterEach, describe, expect, test } from "bun:test";
import {
  flushSync,
  mount,
  unmount,
} from "../../../node_modules/svelte/src/index-client.js";
import ChimePage from "./ChimePage.svelte";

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

function requireButton(root: ParentNode, label: string): HTMLButtonElement {
  const button = buttonByLabel(root, label);
  if (!button) {
    throw new Error(`Expected button "${label}"`);
  }
  return button;
}

function setInputValue(input: HTMLInputElement, value: string): void {
  input.value = value;
  input.dispatchEvent(new window.Event("input", { bubbles: true }));
  flushSync();
}

function setSelectValue(select: HTMLSelectElement, value: string): void {
  select.value = value;
  select.dispatchEvent(new window.Event("change", { bubbles: true }));
  flushSync();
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

function saveBarStatus(root: ParentNode): HTMLElement {
  const status = root.querySelector(".save-bar-status");
  if (!(status instanceof HTMLElement)) {
    throw new Error("Expected save bar status");
  }
  return status;
}

function baseCoreConfig(overrides: Record<string, unknown> = {}) {
  return {
    wifi_ssid: "labnet",
    wifi_password_set: true,
    mqtt_host: "broker.local",
    mqtt_port: 1883,
    mqtt_client_id: "chime",
    mqtt_username: "",
    mqtt_password_set: false,
    mqtt_tls_enabled: false,
    mqtt_tls_validate_certificate: true,
    mqtt_tls_ca_file: "",
    mqtt_tls_cert_file: "",
    mqtt_tls_key_file: "",
    mqtt_topics: ["ring/+/pressed/#"],
    ring_topic: "ring/+/pressed/#",
    notification_success_sound_path: "/usr/local/share/chime/test.wav",
    notification_failure_sound_path: "/usr/local/share/chime/ring.wav",
    volume_ring: 80,
    volume_notifications: 70,
    ...overrides,
  };
}

afterEach(() => {
  globalThis.fetch = originalFetch;
  document.body.replaceChildren();
});

describe("ChimePage", () => {
  test("disables inputs until hydrated, caps retries, and recovers via Retry", async () => {
    let coreCalls = 0;
    globalThis.fetch = async (input: RequestInfo | URL) => {
      const url = String(input instanceof Request ? input.url : input);
      if (url.includes("/api/v1/config/core")) {
        coreCalls += 1;
        if (coreCalls <= 2) {
          return jsonResponse({ error: "temporarily unavailable" }, 500);
        }
        return jsonResponse(baseCoreConfig());
      }
      if (url.includes("/api/v1/mqtt/topics")) {
        return jsonResponse({ topics: ["ring/front/pressed/1"] });
      }
      if (url.includes("/api/v1/ring/sounds")) {
        return jsonResponse({
          sounds: ["ring-default.wav"],
          selected_sound: "ring-default.wav",
        });
      }
      return jsonResponse({ error: `unexpected ${url}` }, 404);
    };

    const messages: Array<{ text: string; isError: boolean }> = [];
    const target = document.createElement("div");
    document.body.append(target);
    const app = mount(ChimePage, {
      target,
      intro: false,
      props: {
        messageText: "Device paired. You are signed in.",
        messageIsError: false,
        setMessage: (text: string, isError = false) => {
          messages.push({ text, isError });
        },
        onLoadFailed: () => {},
        loadRetryDelayMs: 5,
        maxLoadRetries: 1,
      },
    });
    flushSync();

    const retry = await waitFor(() => {
      const button = buttonByLabel(target, "Retry");
      return coreCalls === 2 && button && !button.disabled ? button : null;
    });

    const ssidBefore = target.querySelector("#wifi_ssid") as HTMLInputElement;
    const saveBefore = buttonByLabel(target, "Save & Apply");
    expect(ssidBefore.disabled).toBe(true);
    expect(saveBefore?.disabled).toBe(true);

    await Bun.sleep(30);
    expect(coreCalls).toBe(2);

    retry.click();
    flushSync();

    const ssidAfter = await waitFor(() => {
      const ssid = target.querySelector("#wifi_ssid") as HTMLInputElement;
      return ssid.value === "labnet" && !ssid.disabled ? ssid : null;
    });

    expect(ssidAfter.value).toBe("labnet");
    expect(buttonByLabel(target, "Retry")).toBeUndefined();
    expect(buttonByLabel(target, "Save & Apply")?.disabled).toBe(true);
    expect(messages).toEqual([]);
    expect(target.textContent).toContain("Ring (%)");
    expect(target.textContent).not.toContain("Bell (%)");

    unmount(app);
  });

  test("tracks dirty changes, discards edits, validates, and saves with apply polling", async () => {
    let savedBody: Record<string, unknown> | null = null;
    let pollCalls = 0;

    globalThis.fetch = async (input: RequestInfo | URL, init?: RequestInit) => {
      const url = String(input instanceof Request ? input.url : input);
      const method = (
        init?.method ?? (input instanceof Request ? input.method : "GET")
      ).toUpperCase();

      if (url.includes("/api/v1/config/core") && method === "POST") {
        savedBody = JSON.parse(String(init?.body ?? "{}")) as Record<
          string,
          unknown
        >;
        return jsonResponse({
          ...baseCoreConfig(savedBody),
          apply: { job_id: 4, state: "running" },
        });
      }
      if (url.includes("/api/v1/config/core")) {
        if (savedBody) {
          pollCalls += 1;
          return jsonResponse({
            ...baseCoreConfig(savedBody),
            apply: { job_id: 4, state: "succeeded" },
          });
        }
        return jsonResponse(baseCoreConfig());
      }
      if (url.includes("/api/v1/mqtt/topics")) {
        return jsonResponse({ topics: ["ring/front/pressed/1"] });
      }
      if (url.includes("/api/v1/ring/sounds")) {
        return jsonResponse({ sounds: [], selected_sound: "" });
      }
      return jsonResponse({ error: `unexpected ${url}` }, 404);
    };

    const messages: Array<{ text: string; isError: boolean }> = [];
    const target = document.createElement("div");
    document.body.append(target);
    const app = mount(ChimePage, {
      target,
      intro: false,
      props: {
        messageText: "",
        messageIsError: false,
        setMessage: (text: string, isError = false) => {
          messages.push({ text, isError });
        },
        onLoadFailed: () => {},
      },
    });

    const hostInput = await waitFor(() => {
      const el = target.querySelector("#mqtt_host") as HTMLInputElement;
      return el && !el.disabled ? el : null;
    });

    const saveBtn = requireButton(target, "Save & Apply");
    const discardBtn = requireButton(target, "Discard");
    expect(saveBtn.disabled).toBe(true);
    expect(discardBtn.disabled).toBe(true);

    setInputValue(hostInput, "new-broker.local");
    expect(saveBtn.disabled).toBe(false);
    expect(discardBtn.disabled).toBe(false);
    expect(target.textContent).toContain("Unsaved changes");

    discardBtn.click();
    flushSync();
    expect(hostInput.value).toBe("broker.local");
    expect(saveBtn.disabled).toBe(true);

    const portInput = target.querySelector("#mqtt_port") as HTMLInputElement;
    setInputValue(portInput, "99999");
    saveBtn.click();
    flushSync();
    await Bun.sleep(20);
    expect(savedBody).toBeNull();
    expect(target.textContent).toContain("Port must be an integer");

    setInputValue(portInput, "8883");
    const topicPill = requireButton(target, "ring/front/pressed/1");
    topicPill.click();
    flushSync();
    expect(
      (target.querySelector("#ring_topic") as HTMLInputElement).value,
    ).toBe("ring/front/pressed/1");

    expect(target.querySelector("#mqtt_tls_ca_file")).toBeNull();
    const tlsCheckbox = target.querySelector(
      "#mqtt_tls_enabled",
    ) as HTMLInputElement;
    tlsCheckbox.click();
    flushSync();
    expect(target.querySelector("#mqtt_tls_ca_file")).not.toBeNull();

    saveBtn.click();
    flushSync();

    await waitFor(() =>
      messages.some((entry) => entry.text === "Saved and applied."),
    );
    expect(savedBody).not.toBeNull();
    expect(savedBody?.mqtt_port).toBe(8883);
    expect(savedBody?.ring_topic).toBe("ring/front/pressed/1");
    expect(savedBody?.mqtt_tls_enabled).toBe(true);
    expect(pollCalls).toBe(1);
    expect(saveBtn.disabled).toBe(true);

    unmount(app);
  });

  test("loads ring sounds even if observed topics fail and supports scan, upload, and activation", async () => {
    let resolveScan!: (res: Response) => void;
    let uploadedName = "";
    let activatedName = "";

    globalThis.fetch = async (input: RequestInfo | URL, init?: RequestInit) => {
      const url = String(input instanceof Request ? input.url : input);
      const method = (
        init?.method ?? (input instanceof Request ? input.method : "GET")
      ).toUpperCase();

      if (url.includes("/api/v1/config/core")) {
        return jsonResponse(baseCoreConfig());
      }
      if (url.includes("/api/v1/mqtt/topics")) {
        return jsonResponse({ error: "mqtt offline" }, 503);
      }
      if (url.includes("/api/v1/ring/sounds/select") && method === "POST") {
        const body = JSON.parse(String(init?.body ?? "{}")) as {
          name: string;
        };
        activatedName = body.name;
        return jsonResponse({ selected: body.name, selection_persisted: true });
      }
      if (url.includes("/api/v1/ring/sounds/") && method === "PUT") {
        uploadedName = decodeURIComponent(url.split("/").pop() ?? "");
        return jsonResponse({ message: "uploaded" });
      }
      if (url.includes("/api/v1/ring/sounds")) {
        const sounds = uploadedName
          ? ["ring-default.wav", uploadedName]
          : ["ring-default.wav"];
        return jsonResponse({
          sounds,
          selected_sound: activatedName || "ring-default.wav",
        });
      }
      if (url.includes("/api/v1/wifi/scan")) {
        return new Promise<Response>((resolve) => {
          resolveScan = resolve;
        });
      }
      return jsonResponse({ error: `unexpected ${url}` }, 404);
    };

    const target = document.createElement("div");
    document.body.append(target);
    const app = mount(ChimePage, {
      target,
      intro: false,
      props: {
        messageText: "",
        messageIsError: false,
        setMessage: () => {},
        onLoadFailed: () => {},
      },
    });

    const soundSelect = await waitFor(() => {
      const el = target.querySelector(
        "#ring_sound_select",
      ) as HTMLSelectElement;
      return el && el.options.length > 1 ? el : null;
    });
    expect(soundSelect.options[1]?.textContent).toContain(
      "ring-default.wav (Active)",
    );

    const scanBtn = requireButton(target, "Scan Networks");
    scanBtn.click();
    flushSync();
    expect(buttonByLabel(target, "Scanning…")?.disabled).toBe(true);

    resolveScan(
      jsonResponse({
        networks: [{ ssid: "GuestNet", signal_dbm: -55, security: "WPA2" }],
      }),
    );

    const scanSelect = await waitFor(() => {
      const el = target.querySelector("#scan_results") as HTMLSelectElement;
      return el && [...el.options].some((option) => option.value === "GuestNet")
        ? el
        : null;
    });
    setSelectValue(scanSelect, "GuestNet");
    expect((target.querySelector("#wifi_ssid") as HTMLInputElement).value).toBe(
      "GuestNet",
    );

    const fileInput = target.querySelector(
      "#ring_sound_upload",
    ) as HTMLInputElement;
    const wavFile = new File([new Uint8Array([1, 2, 3, 4])], "Front Bell.wav", {
      type: "audio/wav",
    });
    Object.defineProperty(fileInput, "files", {
      configurable: true,
      value: [wavFile],
    });
    fileInput.dispatchEvent(new window.Event("change", { bubbles: true }));
    flushSync();

    const uploadBtn = requireButton(target, "Upload Sound");
    expect(uploadBtn.disabled).toBe(false);
    uploadBtn.click();
    flushSync();

    await waitFor(() => uploadedName === "ring-front-bell.wav");
    await waitFor(() => uploadBtn.disabled);
    expect(soundSelect.value).toBe("ring-front-bell.wav");
    expect(target.textContent).toContain("Active sound: ring-default.wav");

    const activateBtn = requireButton(target, "Activate Selected Sound");
    activateBtn.click();
    flushSync();

    await waitFor(() => activatedName === "ring-front-bell.wav");
    await waitFor(() =>
      target.textContent?.includes("Active sound: ring-front-bell.wav"),
    );

    unmount(app);
  });

  test("allows retrying apply without re-editing after an apply failure", async () => {
    let saveCalls = 0;
    const messages: Array<{ text: string; isError: boolean }> = [];

    globalThis.fetch = async (input: RequestInfo | URL, init?: RequestInit) => {
      const url = String(input instanceof Request ? input.url : input);
      const method = (
        init?.method ?? (input instanceof Request ? input.method : "GET")
      ).toUpperCase();

      if (url.includes("/api/v1/config/core") && method === "POST") {
        saveCalls += 1;
        return jsonResponse({
          ...baseCoreConfig({ wifi_ssid: "labnet-updated" }),
          apply: {
            job_id: saveCalls,
            state: saveCalls === 1 ? "running" : "succeeded",
          },
        });
      }
      if (url.includes("/api/v1/config/core") && method === "GET") {
        if (saveCalls === 1) {
          return jsonResponse({
            ...baseCoreConfig({ wifi_ssid: "labnet-updated" }),
            apply: {
              job_id: 1,
              state: "failed",
              error: "network restart failed",
            },
          });
        }
        return jsonResponse(baseCoreConfig());
      }
      if (url.includes("/api/v1/mqtt/topics")) {
        return jsonResponse({ topics: [] });
      }
      if (url.includes("/api/v1/ring/sounds")) {
        return jsonResponse({ sounds: [], selected_sound: "" });
      }
      return jsonResponse({ error: `unexpected ${url}` }, 404);
    };

    const target = document.createElement("div");
    document.body.append(target);
    const app = mount(ChimePage, {
      target,
      intro: false,
      props: {
        messageText: "",
        messageIsError: false,
        setMessage: (text: string, isError = false) => {
          messages.push({ text, isError });
        },
        onLoadFailed: () => {},
      },
    });

    const ssidInput = await waitFor(() => {
      const el = target.querySelector("#wifi_ssid") as HTMLInputElement;
      return el && !el.disabled && el.value === "labnet" ? el : null;
    });
    setInputValue(ssidInput, "labnet-updated");

    requireButton(target, "Save & Apply").click();
    flushSync();

    await waitFor(() =>
      messages.some(
        (entry) =>
          entry.isError && entry.text.includes("network restart failed"),
      ),
    );
    const retryBtn = await waitFor(() => buttonByLabel(target, "Retry Apply"));
    expect(retryBtn.disabled).toBe(false);
    expect(saveBarStatus(target).classList.contains("error")).toBe(true);
    expect(saveBarStatus(target).textContent?.trim()).toBe("Apply failed");

    retryBtn.click();
    flushSync();

    await waitFor(() =>
      messages.some(
        (entry) => !entry.isError && entry.text === "Saved and applied.",
      ),
    );
    expect(saveCalls).toBe(2);
    expect(requireButton(target, "Save & Apply").disabled).toBe(true);
    expect(saveBarStatus(target).classList.contains("error")).toBe(false);
    expect(saveBarStatus(target).textContent?.trim()).toBe("All changes saved");

    unmount(app);
  });

  test("reports an unknown apply outcome when webd resets apply status", async () => {
    let saved = false;
    const messages: Array<{ text: string; isError: boolean }> = [];
    globalThis.fetch = async (input: RequestInfo | URL, init?: RequestInit) => {
      const url = String(input instanceof Request ? input.url : input);
      const method = (init?.method ?? "GET").toUpperCase();
      if (url.includes("/api/v1/config/core") && method === "POST") {
        saved = true;
        return jsonResponse({
          ...baseCoreConfig({ mqtt_host: "new-broker.local" }),
          apply: { job_id: 4, state: "running" },
        });
      }
      if (url.includes("/api/v1/config/core")) {
        return jsonResponse(
          saved
            ? {
                ...baseCoreConfig({ mqtt_host: "new-broker.local" }),
                apply: { job_id: 0, state: "idle" },
              }
            : baseCoreConfig(),
        );
      }
      if (url.includes("/api/v1/mqtt/topics")) {
        return jsonResponse({ topics: [] });
      }
      if (url.includes("/api/v1/ring/sounds")) {
        return jsonResponse({ sounds: [], selected_sound: "" });
      }
      return jsonResponse({ error: `unexpected ${url}` }, 404);
    };

    const target = document.createElement("div");
    document.body.append(target);
    const app = mount(ChimePage, {
      target,
      intro: false,
      props: {
        messageText: "",
        messageIsError: false,
        setMessage: (text: string, isError = false) => {
          messages.push({ text, isError });
        },
        onLoadFailed: () => {},
      },
    });

    const hostInput = await waitFor(() => {
      const el = target.querySelector("#mqtt_host") as HTMLInputElement;
      return el && !el.disabled ? el : null;
    });
    setInputValue(hostInput, "new-broker.local");
    requireButton(target, "Save & Apply").click();
    flushSync();

    await waitFor(() => messages.length > 1);
    expect(messages.at(-1)).toEqual({
      text: "Saved. Apply status unknown, reload to confirm.",
      isError: false,
    });
    expect(messages.some((entry) => entry.text === "Saved and applied.")).toBe(
      false,
    );
    expect(buttonByLabel(target, "Retry Apply")).toBeUndefined();

    unmount(app);
  });

  test("focuses and scrolls to the first invalid field when validation fails", async () => {
    let saveCalls = 0;
    globalThis.fetch = async (input: RequestInfo | URL, init?: RequestInit) => {
      const url = String(input instanceof Request ? input.url : input);
      const method = (init?.method ?? "GET").toUpperCase();
      if (url.includes("/api/v1/config/core") && method === "POST") {
        saveCalls += 1;
        return jsonResponse(baseCoreConfig());
      }
      if (url.includes("/api/v1/config/core")) {
        return jsonResponse(baseCoreConfig());
      }
      if (url.includes("/api/v1/mqtt/topics")) {
        return jsonResponse({ topics: [] });
      }
      if (url.includes("/api/v1/ring/sounds")) {
        return jsonResponse({ sounds: [], selected_sound: "" });
      }
      return jsonResponse({ error: `unexpected ${url}` }, 404);
    };

    const target = document.createElement("div");
    document.body.append(target);
    const app = mount(ChimePage, {
      target,
      intro: false,
      props: {
        messageText: "",
        messageIsError: false,
        setMessage: () => {},
        onLoadFailed: () => {},
      },
    });

    const portInput = await waitFor(() => {
      const el = target.querySelector("#mqtt_port") as HTMLInputElement;
      return el && !el.disabled ? el : null;
    });
    const volumeInput = target.querySelector(
      "#volume_ring",
    ) as HTMLInputElement;
    const scrolled: string[] = [];
    for (const input of [portInput, volumeInput]) {
      input.scrollIntoView = () => {
        scrolled.push(input.id);
      };
    }

    setInputValue(volumeInput, "101");
    setInputValue(portInput, "99999");
    requireButton(target, "Save & Apply").click();
    flushSync();

    await waitFor(() => document.activeElement === portInput);
    expect(scrolled).toEqual(["mqtt_port"]);
    expect(volumeInput.getAttribute("aria-invalid")).toBe("true");
    expect(saveCalls).toBe(0);

    unmount(app);
  });

  test("shows a save failure in the save bar until discarded", async () => {
    const messages: Array<{ text: string; isError: boolean }> = [];
    globalThis.fetch = async (input: RequestInfo | URL, init?: RequestInit) => {
      const url = String(input instanceof Request ? input.url : input);
      const method = (init?.method ?? "GET").toUpperCase();
      if (url.includes("/api/v1/config/core") && method === "POST") {
        return jsonResponse(
          { error: "internal_error", message: "Disk full." },
          500,
        );
      }
      if (url.includes("/api/v1/config/core")) {
        return jsonResponse(baseCoreConfig());
      }
      if (url.includes("/api/v1/mqtt/topics")) {
        return jsonResponse({ topics: [] });
      }
      if (url.includes("/api/v1/ring/sounds")) {
        return jsonResponse({ sounds: [], selected_sound: "" });
      }
      return jsonResponse({ error: `unexpected ${url}` }, 404);
    };

    const target = document.createElement("div");
    document.body.append(target);
    const app = mount(ChimePage, {
      target,
      intro: false,
      props: {
        messageText: "",
        messageIsError: false,
        setMessage: (text: string, isError = false) => {
          messages.push({ text, isError });
        },
        onLoadFailed: () => {},
      },
    });

    const hostInput = await waitFor(() => {
      const el = target.querySelector("#mqtt_host") as HTMLInputElement;
      return el && !el.disabled ? el : null;
    });
    setInputValue(hostInput, "new-broker.local");
    requireButton(target, "Save & Apply").click();
    flushSync();

    await waitFor(() =>
      messages.some((entry) => entry.isError && entry.text === "Disk full."),
    );
    await waitFor(() => !requireButton(target, "Save & Apply").disabled);
    expect(saveBarStatus(target).classList.contains("error")).toBe(true);
    expect(saveBarStatus(target).textContent?.trim()).toBe("Save failed");

    requireButton(target, "Discard").click();
    flushSync();
    expect(saveBarStatus(target).classList.contains("error")).toBe(false);
    expect(saveBarStatus(target).textContent?.trim()).toBe("All changes saved");

    unmount(app);
  });
});
