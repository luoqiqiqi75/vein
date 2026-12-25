// DOM helpers only. The VE code for each example is in its HTML file.
const demo = (() => {
  const status = document.querySelector("small");
  const button = document.querySelector("button");
  const cpp = new URLSearchParams(location.search).has("cpp");
  const url = cpp ? "ws://127.0.0.1:12198/ws" : "ws://127.0.0.1:12199/ws";
  for (const link of document.querySelectorAll("nav a")) {
    if (cpp) link.search = "?cpp";
  }
  document.querySelector(cpp ? "#cpp" : "#shared")?.setAttribute("aria-current", "true");

  function show(value) {
    document.querySelector("output").value = String(value);
  }
  function fail(error) {
    button.disabled = true;
    status.setAttribute("role", "alert");
    status.textContent = error.message + ". Check the server and reload this page.";
  }
  function ready(advance, message = "Connected to " + url) {
    status.textContent = message;
    button.disabled = false;
    button.onclick = async () => {
      button.disabled = true;
      try {
        await advance();
        if (!status.hasAttribute("role")) button.disabled = false;
      } catch (error) {
        fail(error);
      }
    };
  }
  return {url, show, ready, fail};
})();
