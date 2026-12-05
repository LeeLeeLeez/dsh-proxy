/**
 * DSH-Proxy - Node 层兜底补丁（通过 NODE_OPTIONS=--require 预加载）
 *
 * 为什么需要它：
 *   Node 24 的 NODE_USE_ENV_PROXY 只覆盖 fetch(undici) 与 http/https 的默认路径，
 *   而 `ws` 这类库自己维护“直连 socket + TLS 升级”的通道，完全不看 HTTPS_PROXY。
 *   DSH 的 harness 运行时正是用 ws 连 harness.deepseek.com，实测会绕过代理直连。
 *
 * 做法：把 http/https Agent 的 createConnection 换成“先向本地桥发 CONNECT，再在其上做 TLS”，
 *       于是 ws / 任何基于 http.request 的客户端都自动走代理。
 *
 * 安全策略：任何异常（桥没起、握手失败）都退化为原始直连，绝不把宿主网络搞挂。
 */
'use strict';

const http = require('node:http');
const https = require('node:https');
const net = require('node:net');
const tls = require('node:tls');

if (!global.__dshProxyPreloadInstalled) {
  global.__dshProxyPreloadInstalled = true;
  writeLoadMarker();
  install();
}

// 诊断用：证明补丁确实进了某个进程（Electron 可能过滤 NODE_OPTIONS，光看环境变量不可靠）
function writeLoadMarker() {
  try {
    const fs = require('node:fs');
    const path = require('node:path');
    const dir = path.join(process.env.LOCALAPPDATA || process.cwd(), 'dsh_proxy', 'logs');
    fs.mkdirSync(dir, { recursive: true });
    const argvHint = (process.argv[1] || '').split(/[\\/]/).slice(-2).join('/');
    const line = `${new Date().toISOString()} pid=${process.pid} argv=${argvHint} ELECTRON_RUN_AS_NODE=${process.env.ELECTRON_RUN_AS_NODE || '0'}\n`;
    fs.appendFileSync(path.join(dir, 'node-preload.log'), line);
  } catch {
    /* 诊断失败不影响功能 */
  }
}

function install() {
  const proxy = parseProxyEnv();
  if (!proxy) return;

  const noProxy = String(process.env.NO_PROXY || process.env.no_proxy || '')
    .split(',')
    .map((item) => item.trim().toLowerCase().replace(/^\./, ''))
    .filter(Boolean);
  const LOOPBACK = /^(localhost|127\.|::1$|\[::1\]$|0\.0\.0\.0$)/i;

  function shouldBypass(host) {
    if (!host) return true;
    if (LOOPBACK.test(host)) return true;
    if (host === proxy.host) return true;
    const lower = String(host).toLowerCase();
    for (const entry of noProxy) {
      if (lower === entry || lower.endsWith(`.${entry}`)) return true;
    }
    return false;
  }

  // 在本地桥上开一条隧道；失败通过 err 返回，由调用方退化为直连
  function openTunnel(targetHost, targetPort, callback) {
    let settled = false;
    const done = (err, socket) => {
      if (settled) return;
      settled = true;
      callback(err, socket);
    };

    const socket = net.connect({ host: proxy.host, port: proxy.port });
    socket.setNoDelay(true);
    socket.setTimeout(10000);
    socket.once('timeout', () => {
      socket.destroy();
      done(new Error('proxy tunnel timeout'));
    });
    socket.once('error', (err) => done(err));
    socket.once('connect', () => {
      const hostHeader = targetHost.includes(':') ? `[${targetHost}]` : targetHost;
      socket.write(`CONNECT ${hostHeader}:${targetPort} HTTP/1.1\r\nHost: ${hostHeader}:${targetPort}\r\n\r\n`);

      let buffer = Buffer.alloc(0);
      const onData = (chunk) => {
        buffer = Buffer.concat([buffer, chunk]);
        const end = buffer.indexOf('\r\n\r\n');
        if (end < 0) {
          if (buffer.length > 16384) {
            socket.off('data', onData);
            socket.destroy();
            done(new Error('proxy response too large'));
          }
          return;
        }
        socket.off('data', onData);
        socket.setTimeout(0);
        const head = buffer.subarray(0, end).toString('latin1');
        const rest = buffer.subarray(end + 4);
        if (!/^HTTP\/1\.[01] 200/.test(head)) {
          socket.destroy();
          done(new Error(`proxy CONNECT rejected: ${head.split('\r\n')[0]}`));
          return;
        }
        if (rest.length) socket.unshift(rest);
        done(null, socket);
      };
      socket.on('data', onData);
    });
  }

  // 直连（补丁失败时的退路，也用于回环目标）
  function directConnect(options, withTls, callback) {
    const socket = net.connect({ host: options.host, port: options.port });
    socket.setNoDelay(true);
    socket.once('error', (err) => callback(err));
    socket.once('connect', () => {
      if (!withTls) {
        callback(null, socket);
        return;
      }
      startTls(socket, options, callback);
    });
  }

  function startTls(socket, options, callback) {
    const secure = tls.connect({
      socket,
      servername: options.servername || options.host,
      rejectUnauthorized: options.rejectUnauthorized !== false,
    });
    secure.once('error', (err) => callback(err));
    secure.once('secureConnect', () => callback(null, secure));
  }

  function makeCreateConnection(withTls) {
    return function createConnection(options, callback) {
      const host = options.host || options.hostname;
      const port = Number(options.port) || (withTls ? 443 : 80);
      if (shouldBypass(host)) {
        directConnect({ ...options, host, port }, withTls, callback);
        return;
      }
      openTunnel(host, port, (err, tunnelSocket) => {
        if (err || !tunnelSocket) {
          directConnect({ ...options, host, port }, withTls, callback); // fail-open
          return;
        }
        if (!withTls) {
          callback(null, tunnelSocket);
          return;
        }
        startTls(tunnelSocket, options, callback);
      });
    };
  }

  class HttpTunnelAgent extends http.Agent {
    createConnection(options, callback) {
      return makeCreateConnection(false)(options, callback);
    }
  }

  class HttpsTunnelAgent extends https.Agent {
    createConnection(options, callback) {
      return makeCreateConnection(true)(options, callback);
    }
  }

  const agents = {
    http: new HttpTunnelAgent({ keepAlive: false }),
    https: new HttpsTunnelAgent({ keepAlive: false }),
  };

  function wrapRequest(original, agent) {
    const wrapped = function request(options, callback) {
      try {
        let opts;
        if (typeof options === 'string' || options instanceof URL) {
          const url = typeof options === 'string' ? new URL(options) : options;
          opts = {
            protocol: url.protocol,
            hostname: url.hostname,
            port: url.port || undefined,
            path: `${url.pathname}${url.search}`,
            auth: url.username ? `${decodeURIComponent(url.username)}:${decodeURIComponent(url.password)}` : undefined,
          };
        } else if (options && typeof options === 'object') {
          opts = { ...options };
        } else {
          return original.apply(this, arguments);
        }

        const host = opts.hostname || opts.host;
        if (!host || shouldBypass(String(host))) return original.apply(this, arguments);
        if (typeof opts.createConnection === 'function') return original.apply(this, arguments);

        opts.agent = agent;
        return original.call(this, opts, callback);
      } catch {
        return original.apply(this, arguments);
      }
    };
    wrapped.__dshProxyPatched = true;
    return wrapped;
  }

  if (http.request && !http.request.__dshProxyPatched) {
    http.request = wrapRequest(http.request, agents.http);
    http.get = function get(input, options, callback) {
      const req = typeof options === 'function' ? http.request(input, options) : http.request(input, options, callback);
      req.end();
      return req;
    };
  }

  if (https.request && !https.request.__dshProxyPatched) {
    https.request = wrapRequest(https.request, agents.https);
    https.get = function get(input, options, callback) {
      const req = typeof options === 'function' ? https.request(input, options) : https.request(input, options, callback);
      req.end();
      return req;
    };
  }
}

function parseProxyEnv() {
  const raw = process.env.DSH_PROXY_BRIDGE || process.env.HTTPS_PROXY || process.env.https_proxy ||
    process.env.HTTP_PROXY || process.env.http_proxy;
  if (!raw) return null;
  try {
    const url = new URL(raw.includes('://') ? raw : `http://${raw}`);
    if (!url.hostname || !url.port) return null;
    return { host: url.hostname, port: Number(url.port) };
  } catch {
    return null;
  }
}
