/* Embedded connection-timeout error page (generated from ERR_CONNECTION_TIMED_OUT.html; do not edit the .html by hand here) */
#ifndef SQUARE_ERR_CONNECTION_TIMED_OUT_HTML_H
#define SQUARE_ERR_CONNECTION_TIMED_OUT_HTML_H

static const char kErrConnectionTimedOutHtml[] = R"SQERRHTML(<!DOCTYPE html>
<html lang="en">
<head>
  <meta charset="UTF-8">
  <meta name="viewport" content="width=device-width, initial-scale=1.0">
  <title>This site can't be reached</title>
  <style>
    * {
      box-sizing: border-box;
      margin: 0;
      padding: 0;
    }

    :root {
      --bg: #131418;
      --on-surface: #e6e8ee;
      --on-surface-variant: #a8adb9;
      --outline: #2e313a;
      --primary: #8ab4ff;
      --on-primary: #0a2a5e;
      --primary-container: #1c3a6e;
      --on-primary-container: #d6e3ff;
      --surface-variant: #1f2229;
    }

    body {
      font-family: -apple-system, BlinkMacSystemFont, 'Segoe UI', Roboto,
        'Helvetica Neue', Arial, 'Noto Sans', sans-serif;
      background: var(--bg);
      color: var(--on-surface);
      display: flex;
      align-items: center;
      justify-content: center;
      min-height: 100vh;
      padding: 24px;
      -webkit-font-smoothing: antialiased;
    }

    .error-container {
      max-width: 640px;
      width: 100%;
      position: relative;
    }

    .error-icon {
      margin-bottom: 28px;
      display: flex;
      align-items: flex-start;
      justify-content: flex-start;
    }

    .error-icon img {
      width: 240px;
      height: 240px;
      object-fit: contain;
      margin-top: 80px;
      margin-bottom: -80px;
      position: relative;
      z-index: 2;
      filter: brightness(0) saturate(100%) invert(72%) sepia(38%) saturate(1000%) hue-rotate(190deg) brightness(105%) contrast(102%);
    }

    h1 {
      font-size: 26px;
      font-weight: 500;
      letter-spacing: -0.01em;
      line-height: 1.3;
      color: var(--on-surface);
      margin-bottom: 12px;
    }

    p {
      font-size: 15px;
      line-height: 1.65;
      color: var(--on-surface-variant);
      margin-bottom: 10px;
    }

    p strong {
      color: var(--on-surface);
      font-weight: 600;
    }

    .actions {
      margin-top: 28px;
      display: flex;
      gap: 12px;
      flex-wrap: wrap;
    }

    .retry-btn {
      background: var(--primary);
      color: var(--on-primary);
      border: none;
      border-radius: 999px;
      padding: 12px 28px;
      font-size: 14px;
      font-weight: 600;
      letter-spacing: 0.01em;
      cursor: pointer;
      font-family: inherit;
      transition: background 0.18s ease, transform 0.12s ease;
    }

    .retry-btn:hover {
      background: #a6c8ff;
    }

    .retry-btn:active {
      transform: scale(0.97);
      background: #7aa8f5;
    }

    .details {
      margin-top: 32px;
      border-top: 1px solid var(--outline);
      padding-top: 18px;
    }

    .details summary {
      cursor: pointer;
      font-size: 13.5px;
      color: var(--primary);
      font-weight: 600;
      list-style: none;
      display: inline-flex;
      align-items: center;
      gap: 8px;
      user-select: none;
      padding: 8px 14px 8px 10px;
      border-radius: 999px;
      background: rgba(138, 180, 255, 0.08);
      transition: background 0.18s ease;
    }

    .details summary:hover {
      background: rgba(138, 180, 255, 0.16);
    }

    .details summary::-webkit-details-marker {
      display: none;
    }

    .details summary::before {
      content: '';
      display: inline-block;
      width: 0;
      height: 0;
      border-left: 5px solid var(--primary);
      border-top: 4px solid transparent;
      border-bottom: 4px solid transparent;
      transition: transform 0.18s ease;
    }

    .details[open] summary::before {
      transform: rotate(90deg);
    }

    .details-content {
      margin-top: 16px;
      font-size: 13.5px;
      color: var(--on-surface-variant);
      line-height: 1.75;
      padding: 16px 18px;
      background: var(--surface-variant);
      border-radius: 18px;
    }

    .details-content p {
      font-size: 13.5px;
      color: var(--on-surface-variant);
      margin-bottom: 10px;
    }

    .details-content p:last-child {
      margin-bottom: 0;
    }

    .details-content code {
      background: #2a2e37;
      border-radius: 6px;
      padding: 2px 7px;
      font-family: 'Roboto Mono', 'Courier New', monospace;
      font-size: 12px;
      color: var(--on-primary-container);
    }

    .error-code {
      font-size: 12px;
      letter-spacing: 0.04em;
      text-transform: uppercase;
      color: #7b8294;
      margin-top: 28px;
      font-weight: 600;
      padding-top: 18px;
      border-top: 1px solid var(--outline);
    }

    @media (max-width: 520px) {
      h1 {
        font-size: 22px;
      }

      .error-icon img {
        width: 180px;
        height: 180px;
        margin-top: 60px;
        margin-bottom: -60px;
      }
    }
  </style>
</head>
<body>
  <div class="error-container">
    <div class="error-icon">
      <img src="err_connection_timed_out.png" alt="Connection failed">
    </div>

    <h1>This site can't be reached</h1>

    <p><strong>example.com</strong> took too long to respond.</p>

    <div class="actions">
      <button class="retry-btn" onclick="location.reload()">Reload</button>
    </div>

    <div class="details">
      <details>
        <summary>Details</summary>
        <div class="details-content">
          <p>Check your internet connection</p>
          <p>Check any cables and reboot any routers, modems, or other network devices you may be using.</p>
          <p>Allow Square to access the network in your firewall or antivirus settings.</p>
          <p>If it is already listed as a program allowed to access the network, try removing it from the list and adding it again.</p>
        </div>
      </details>
    </div>

    <div class="error-code">ERR_CONNECTION_TIMED_OUT</div>
  </div>
</body>
</html>)SQERRHTML";

#endif
