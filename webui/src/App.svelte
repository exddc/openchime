<script lang="ts">
  import { onMount } from "svelte";
  import AuthLoginForm from "./components/AuthLoginForm.svelte";
  import AuthPairForm from "./components/AuthPairForm.svelte";
  import MessageBanner from "./components/MessageBanner.svelte";
  import VersionFooter from "./components/VersionFooter.svelte";
  import {
    errorMessage,
    getAuthStatus,
    login,
    logout,
    pairDevice,
    setAuthErrorHandler,
  } from "./lib/api";
  import { screenFromAuthStatus, type AppScreen } from "./lib/shell";
  import { getActiveProduct } from "./products";

  const activeProduct = getActiveProduct();
  const ProductPage = activeProduct.page;

  let messageText = "";
  let messageIsError = false;
  let screen: AppScreen = "loading";
  let pairingCode = "";
  let setupPassword = "";
  let setupPasswordConfirm = "";
  let loginPassword = "";
  let authBusy = false;
  let productVersion = "unknown";
  let osVersion = "unknown";
  let configVersion = "unknown";
  let isMounted = false;

  function setMessage(text: string, isError = false): void {
    messageText = text;
    messageIsError = isError;
  }

  function clearVersion(): void {
    productVersion = "unknown";
    osVersion = "unknown";
    configVersion = "unknown";
  }

  async function loadSystemVersion(): Promise<void> {
    try {
      const data = await activeProduct.loadVersion();
      if (!isMounted) {
        return;
      }
      productVersion = data.product;
      osVersion = data.os;
      configVersion = data.config;
    } catch (error: unknown) {
      if (!isMounted) {
        return;
      }
      console.warn("loadSystemVersion failed", error);
      clearVersion();
    }
  }

  async function bootstrap(): Promise<void> {
    screen = "loading";
    setMessage("", false);

    const [authResult] = await Promise.allSettled([
      getAuthStatus(),
      loadSystemVersion(),
    ]);

    if (!isMounted) {
      return;
    }

    if (authResult.status === "fulfilled") {
      screen = screenFromAuthStatus(authResult.value);
      return;
    }

    setMessage(errorMessage(authResult.reason), true);
    screen = "error";
  }

  async function submitPairing(): Promise<void> {
    if (setupPassword !== setupPasswordConfirm) {
      throw new Error("Passwords do not match.");
    }
    authBusy = true;
    try {
      await pairDevice(pairingCode.trim(), setupPassword);
      pairingCode = "";
      setupPassword = "";
      setupPasswordConfirm = "";
      screen = "app";
      setMessage("Device paired. You are signed in.", false);
    } finally {
      authBusy = false;
    }
  }

  async function submitLogin(): Promise<void> {
    authBusy = true;
    try {
      await login(loginPassword);
      loginPassword = "";
      screen = "app";
      setMessage("", false);
    } finally {
      authBusy = false;
    }
  }

  async function submitLogout(): Promise<void> {
    authBusy = true;
    try {
      await logout();
      loginPassword = "";
      screen = "login";
      setMessage("Signed out.", false);
    } finally {
      authBusy = false;
    }
  }

  function setProductMessage(text: string, isError = false): void {
    if (screen === "app") {
      setMessage(text, isError);
    }
  }

  function onProductLoadFailed(error: unknown): void {
    if (screen === "app") {
      setMessage(errorMessage(error), true);
    }
  }

  onMount(() => {
    isMounted = true;
    setAuthErrorHandler((kind) => {
      if (!isMounted) {
        return;
      }
      if (kind === "pair") {
        screen = "pair";
        setMessage("This device needs to be paired before continuing.", true);
        return;
      }
      const wasInApp = screen === "app";
      screen = "login";
      loginPassword = "";
      if (wasInApp) {
        setMessage("Your session expired. Sign in again.", true);
      }
    });

    void bootstrap();

    return () => {
      isMounted = false;
      setAuthErrorHandler(null);
    };
  });
</script>

<div class="wrap">
  {#if screen === "app"}
    <header class="card console-header-card">
      <div class="console-header">
        <div>
          <h1>{activeProduct.title}</h1>
          <p>{activeProduct.subtitle}</p>
        </div>
        <button
          class="secondary"
          type="button"
          disabled={authBusy}
          on:click={async () => {
            try {
              await submitLogout();
            } catch (error) {
              setMessage(errorMessage(error), true);
            }
          }}
        >
          {#if authBusy}
            <span class="btn-spinner" aria-hidden="true"></span>
            Signing out…
          {:else}
            Sign out
          {/if}
        </button>
      </div>
    </header>
  {/if}

  <main>
    {#if screen === "loading"}
      <section class="card auth-card">
        <h1>{activeProduct.loadingTitle}</h1>
        <p class="loading-row">
          <span class="spinner" aria-hidden="true"></span>
          <span>{activeProduct.loadingMessage}</span>
        </p>
      </section>
    {:else if screen === "error"}
      <section class="card auth-card">
        <h1>Connection error</h1>
        <p>Could not reach the device administration API.</p>
        <MessageBanner text={messageText} isError={messageIsError} />
        <div class="button-row">
          <button
            type="button"
            on:click={() => {
              void bootstrap();
            }}
          >
            Retry
          </button>
        </div>
      </section>
    {:else if screen === "pair"}
      <AuthPairForm
        title={activeProduct.pairTitle}
        description={activeProduct.pairDescription}
        hint={activeProduct.pairHint}
        bind:pairingCode
        bind:setupPassword
        bind:setupPasswordConfirm
        {authBusy}
        {messageText}
        {messageIsError}
        onSubmit={async () => {
          try {
            await submitPairing();
          } catch (error) {
            setMessage(errorMessage(error), true);
          }
        }}
      />
    {:else if screen === "login"}
      <AuthLoginForm
        bind:loginPassword
        {authBusy}
        {messageText}
        {messageIsError}
        onSubmit={async () => {
          try {
            await submitLogin();
          } catch (error) {
            setMessage(errorMessage(error), true);
          }
        }}
      />
    {:else}
      <ProductPage
        {messageText}
        {messageIsError}
        setMessage={setProductMessage}
        onLoadFailed={onProductLoadFailed}
      />
    {/if}
  </main>

  <VersionFooter
    productLabel={activeProduct.versionLabel}
    {productVersion}
    {osVersion}
    {configVersion}
  />
</div>
