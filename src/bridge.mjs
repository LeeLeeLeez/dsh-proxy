#!/usr/bin/env node
/**
 * DSH-Proxy 本地代理桥
 *
 * 背景：DeepSeek Harness = Electron 44 + Node 24。实测它同时走两条网络栈：
 *   1) Chromium 网络栈（界面 / 渲染进程 / net 模块） —— 认 --proxy-server，也认系统代理；
 *   2) Node 运行时（agent 的模型调用等） —— 只有设置 NODE_USE_ENV_PROXY=1 后才认 HTTPS_PROXY。
 * 而 Node 侧的环境变量代理只支持 http(s) 代理，不支持 socks5（更没有用户名密码）。
 *
 * 本文件因此在本机 127.0.0.1 上开一个“无认证的 HTTP 代理”，把请求转发到真正的上游
 * （SOCKS5 或 HTTP，支持用户名密码、域名交给上游解析）。这样两条栈都能用同一个入口：
 *   Chromium  -> --proxy-server=http://127.0.0.1:<bridgePort>
 *   Node      -> NODE_USE_ENV_PROXY=1 + HTTPS_PROXY=http://127.0.0.1:<bridgePort>
 *
 * 只监听回环地址，等于“只服务被启动器拉起来的这个应用”，不接管系统流量、不需要 TUN。
 */

import net from 'node:net';
import fs from 'node:fs';
import path from 'node:path';
import process from 'node:process';
import { fileURLToPath } from 'node:url';

const scriptDir = path.dirname(fileURLToPath(import.meta.url));

// ---------------------------------------------------------------- 配置
const DEFAULTS = {
  proxy: { type: 'socks5', host: '127.0.0.1', port: 7892, username: '', password: '' },
  bridge: { port: 17890, host: '127.0.0.1' },
  timeouts: { connect_ms: 8000, handshake_ms: 8000 },
  log_level: 'info',
  log: { dir: '' },
  rules: { direct_domains: [] },
};

function resolveConfigPath(explicit) {
  const candidates = [];
  if (explicit) candidates.push(explicit);
  if (process.env.DSH_PROXY_CONFIG) candidates.push(process.env.DSH_PROXY_CONFIG);
  candidates.push(path.resolve(scriptDir, '..', 'config', 'dsh_proxy.json'));
  const localAppData = process.env.LOCALAPPDATA;
  if (localAppData) candidates.push(path.join(localAppData, 'dsh_proxy', 'dsh_proxy.json'));
  return candidates.find((file) => file && fs.existsSync(file)) ?? null;
}

function loadConfig(explicit) {
  const configPath = resolveConfigPath(explicit);
  if (!configPath) {
    throw new Error('找不到配置文件 dsh_proxy.json（可放在 config/ 目录或 %LOCALAPPDATA%\\dsh_proxy\\）');
  }
  let raw = fs.readFileSync(configPath, 'utf8');
  if (raw.charCodeAt(0) === 0xfeff) raw = raw.slice(1);
  const parsed = JSON.parse(raw);
  const config = {
    ...DEFAULTS,
    ...parsed,
    proxy: { ...DEFAULTS.proxy, ...(parsed.proxy ?? {}) },
    bridge: { ...DEFAULTS.bridge, ...(parsed.bridge ?? {}) },
    timeouts: { ...DEFAULTS.timeouts, ...(parsed.timeouts ?? {}) },
    rules: { ...DEFAULTS.rules, ...(parsed.rules ?? {}) },
    log: { ...DEFAULTS.log, ...(parsed.log ?? {}) },
  };
  config.proxy.type = String(config.proxy.type ?? 'socks5').toLowerCase();
  config.proxy.port = Number(config.proxy.port) || 0;
  config.bridge.port = Number(config.bridge.port) || DEFAULTS.bridge.port;
  return { config, configPath };
}

// ---------------------------------------------------------------- 日志
function createLogger(config) {
  const level = String(config.log_level ?? 'info').toLowerCase();
  const levels = { debug: 10, info: 20, warn: 30, error: 40, off: 100 };
  const threshold = levels[level] ?? 20;
  const dir = config.log?.dir || path.join(process.env.LOCALAPPDATA || process.cwd(), 'dsh_proxy', 'logs');
  let stream = null;
  try {
    fs.mkdirSync(dir, { recursive: true });
    stream = fs.createWriteStream(path.join(dir, 'bridge.log'), { flags: 'a' });
  } catch {
    stream = null; // 日志写不了也绝不影响转发
  }
  const write = (tag, message) => {
    const line = `${new Date().toISOString()} [${tag}] ${message}`;
    if (stream) stream.write(line + '\n');
    if (process.env.DSH_PROXY_VERBOSE === '1' || level === 'debug') console.log(line);
  };
  return {
    dir,
    debug: (m) => threshold <= 10 && write('DEBUG', m),
    info: (m) => threshold <= 20 && write('INFO ', m),
    warn: (m) => threshold <= 30 && write('WARN ', m),
    error: (m) => threshold <= 40 && write('ERROR', m),
  };
}

// ---------------------------------------------------------------- 读取工具
// 顺序读取固定字节数（代理握手都是定长/带长度前缀的，顺序读足够用）
class EarlyCloseError extends Error {}

class Reader {
  #buffer = Buffer.alloc(0);
  #ended = false;
  #error = null;
  #pending = null;
  #onData;
  #onEnd;
  #onError;

  constructor(socket) {
    this.socket = socket;
    this.#onData = (chunk) => {
      this.#buffer = this.#buffer.length ? Buffer.concat([this.#buffer, chunk]) : chunk;
      this.#flush();
    };
    this.#onEnd = () => {
      this.#ended = true;
      this.#flush();
    };
    this.#onError = (err) => {
      this.#error = err;
      this.#flush();
    };
    socket.on('data', this.#onData);
    socket.on('end', this.#onEnd);
    socket.on('error', this.#onError);
  }

  #flush() {
    if (!this.#pending) return;
    const { need, resolve, reject } = this.#pending;
    if (this.#error) {
      this.#pending = null;
      reject(this.#error);
      return;
    }
    if (this.#buffer.length >= need) {
      const out = this.#buffer.subarray(0, need);
      this.#buffer = this.#buffer.subarray(need);
      this.#pending = null;
      resolve(out);
      return;
    }
    if (this.#ended) {
      this.#pending = null;
      reject(new EarlyCloseError('连接在请求头读取完成前关闭'));
    }
  }

  read(count) {
    return new Promise((resolve, reject) => {
      this.#pending = { need: count, resolve, reject };
      this.#flush();
    });
  }

  // 读若干字节直到出现 \r\n\r\n（HTTP 头）
  async readUntilDoubleCrLf(limit = 16 * 1024) {
    let text = '';
    while (text.length < limit) {
      const byte = await this.read(1);
      text += String.fromCharCode(byte[0]);
      if (text.endsWith('\r\n\r\n')) return text;
    }
    throw new Error('响应头过长或格式错误');
  }

  // 解除监听并返回尚未消费的字节，交还给隧道
  detach() {
    this.socket.off('data', this.#onData);
    this.socket.off('end', this.#onEnd);
    this.socket.off('error', this.#onError);
    const rest = this.#buffer;
    this.#buffer = Buffer.alloc(0);
    return rest;
  }
}

// ---------------------------------------------------------------- 地址编码
const ATYP_IPV4 = 0x01;
const ATYP_DOMAIN = 0x03;
const ATYP_IPV6 = 0x04;

function isIpv4(text) {
  const parts = text.split('.');
  return parts.length === 4 && parts.every((p) => /^\d{1,3}$/.test(p) && Number(p) <= 255);
}

function encodeSocks5Address(host) {
  if (isIpv4(host)) {
    return Buffer.concat([Buffer.from([ATYP_IPV4]), Buffer.from(host.split('.').map(Number))]);
  }
  const bytes = Buffer.from(host, 'utf8');
  if (bytes.length > 255) throw new Error('域名过长');
  return Buffer.concat([Buffer.from([ATYP_DOMAIN, bytes.length]), bytes]);
}

function socks5ReplyText(code) {
  return (
    {
      1: '通用失败',
      2: '规则不允许',
      3: '网络不可达',
      4: '主机不可达',
      5: '连接被拒绝',
      6: 'TTL 过期',
      7: '不支持的命令',
      8: '不支持的地址类型',
    }[code] ?? `未知错误(${code})`
  );
}

// ---------------------------------------------------------------- 上游连接
function connectRaw(host, port, timeoutMs) {
  return new Promise((resolve, reject) => {
    const socket = net.connect({ host, port });
    socket.setNoDelay(true);
    const timer = setTimeout(() => {
      socket.destroy();
      reject(new Error(`连接上游 ${host}:${port} 超时（代理软件没启动？）`));
    }, timeoutMs);
    socket.once('connect', () => {
      clearTimeout(timer);
      resolve(socket);
    });
    socket.once('error', (err) => {
      clearTimeout(timer);
      reject(new Error(`连接上游 ${host}:${port} 失败: ${err.message}`));
    });
  });
}

async function openSocks5Tunnel(config, logger, host, port) {
  const upstream = config.proxy;
  const timeout = Number(config.timeouts.connect_ms) || 8000;
  const socket = await connectRaw(upstream.host, upstream.port, timeout);
  const reader = new Reader(socket);

  try {
    const hasAuth = Boolean(upstream.username || upstream.password);
    const methods = hasAuth ? [0x00, 0x02] : [0x00];
    socket.write(Buffer.from([0x05, methods.length, ...methods]));

    const [version, method] = await reader.read(2);
    if (version !== 0x05) {
      throw new Error(`上游不是 SOCKS5（收到版本 ${version}）：把 proxy.type 改成 http，或换成混合端口`);
    }

    if (method === 0x02) {
      if (!hasAuth) throw new Error('上游要求用户名密码，但配置里没有填写');
      const user = Buffer.from(upstream.username, 'utf8');
      const pass = Buffer.from(upstream.password, 'utf8');
      if (user.length > 255 || pass.length > 255) throw new Error('用户名或密码超过 255 字节');
      socket.write(
        Buffer.concat([Buffer.from([0x01, user.length]), user, Buffer.from([pass.length]), pass]),
      );
      const [, status] = await reader.read(2);
      if (status !== 0x00) throw new Error(`上游认证失败（status=${status}），请检查 username/password`);
    } else if (method !== 0x00) {
      throw new Error(`上游选择的认证方式不受支持（method=${method}）`);
    }

    const portBuf = Buffer.from([(port >> 8) & 0xff, port & 0xff]);
    socket.write(Buffer.concat([Buffer.from([0x05, 0x01, 0x00]), encodeSocks5Address(host), portBuf]));

    const head = await reader.read(4);
    if (head[0] !== 0x05) throw new Error(`SOCKS5 响应版本异常(${head[0]})`);
    if (head[1] !== 0x00) throw new Error(`上游拒绝连接 ${host}:${port}：${socks5ReplyText(head[1])}`);

    const atyp = head[3];
    if (atyp === ATYP_IPV4) await reader.read(4);
    else if (atyp === ATYP_IPV6) await reader.read(16);
    else if (atyp === ATYP_DOMAIN) {
      const [len] = await reader.read(1);
      if (len > 0) await reader.read(len);
    } else throw new Error(`未知的 BND.ATYP=${atyp}`);
    await reader.read(2); // BND.PORT

    const leftover = reader.detach();
    if (leftover.length) socket.unshift(leftover);
    return socket;
  } catch (err) {
    reader.detach();
    socket.destroy();
    logger.error(`SOCKS5 上游失败: ${err.message}`);
    throw err;
  }
}

async function openHttpTunnel(config, logger, host, port) {
  const upstream = config.proxy;
  const timeout = Number(config.timeouts.connect_ms) || 8000;
  const socket = await connectRaw(upstream.host, upstream.port, timeout);
  const reader = new Reader(socket);

  try {
    const hostHeader = host.includes(':') ? `[${host}]` : host;
    const auth =
      upstream.username || upstream.password
        ? `Proxy-Authorization: Basic ${Buffer.from(
            `${upstream.username}:${upstream.password}`,
            'utf8',
          ).toString('base64')}\r\n`
        : '';
    socket.write(
      `CONNECT ${hostHeader}:${port} HTTP/1.1\r\nHost: ${hostHeader}:${port}\r\n${auth}` +
        'Proxy-Connection: keep-alive\r\n\r\n',
    );
    const head = await reader.readUntilDoubleCrLf();
    const statusLine = head.split('\r\n')[0];
    const status = Number(statusLine.split(' ')[1]);
    if (status !== 200) {
      throw new Error(
        `上游 HTTP 代理拒绝 CONNECT（${statusLine}）` +
          (status === 407 ? '，需要认证：检查 username/password' : ''),
      );
    }
    const leftover = reader.detach();
    if (leftover.length) socket.unshift(leftover);
    return socket;
  } catch (err) {
    reader.detach();
    socket.destroy();
    logger.error(`HTTP 上游失败: ${err.message}`);
    throw err;
  }
}

function openUpstreamTunnel(config, logger, host, port) {
  if (config.proxy.type === 'http') return openHttpTunnel(config, logger, host, port);
  return openSocks5Tunnel(config, logger, host, port);
}

// ---------------------------------------------------------------- 代理服务
const LOOPBACK_PATTERN = /^(localhost|127\.|::1$|\[::1\]$)/i;

function parseTargetFromRequestLine(line) {
  // CONNECT host:port HTTP/1.1  或  GET http://host:port/path HTTP/1.1
  const parts = line.split(' ');
  if (parts.length < 2) throw new Error('请求行格式错误');
  const method = parts[0];
  let target = parts[1];
  if (method.toUpperCase() === 'CONNECT') {
    const idx = target.lastIndexOf(':');
    if (idx <= 0) throw new Error('CONNECT 目标缺少端口');
    return { method, host: target.slice(0, idx).replace(/^\[|\]$/g, ''), port: Number(target.slice(idx + 1)) };
  }
  const match = /^http:\/\/([^/:]+|\[[^\]]+\])(?::(\d+))?(\/.*)?$/i.exec(target);
  if (!match) throw new Error(`不支持的请求目标: ${target}`);
  const host = match[1].replace(/^\[|\]$/g, '');
  return { method, host, port: Number(match[2] ?? 80), originPath: match[3] ?? '/' };
}

function pipeBoth(a, b, onDone) {
  let closed = false;
  const finish = () => {
    if (closed) return;
    closed = true;
    a.destroy();
    b.destroy();
    onDone?.();
  };
  a.pipe(b);
  b.pipe(a);
  a.on('error', finish);
  b.on('error', finish);
  a.on('close', finish);
  b.on('close', finish);
}

export async function createBridge(options = {}) {
  const { config, configPath } = options.preloaded ?? loadConfig(options.configPath);
  const logger = options.logger ?? createLogger(config);
  const stats = { total: 0, tunneled: 0, direct: 0, failed: 0, bytesUp: 0, bytesDown: 0 };

  const server = net.createServer((client) => {
    client.setNoDelay(true);
    stats.total += 1;
    const reader = new Reader(client);
    let requestLine = '';

    reader
      .readUntilDoubleCrLf()
      .then(async (headerText) => {
        requestLine = headerText.split('\r\n')[0];
        const { method, host, port, originPath } = parseTargetFromRequestLine(requestLine);
        const pending = reader.detach();

        if (!Number.isInteger(port) || port <= 0 || port > 65535) throw new Error(`端口非法: ${port}`);

        const isConnect = method.toUpperCase() === 'CONNECT';

        // 回环目标直连：应用自己的本地服务（DSH 的本地 ws 服务等）绝不能送进上游
        if (LOOPBACK_PATTERN.test(host)) {
          const local = net.connect({ host, port });
          local.setNoDelay(true);
          local.once('connect', () => {
            if (isConnect) client.write('HTTP/1.1 200 Connection Established\r\n\r\n');
            else local.write(`${method} ${originPath} HTTP/1.1\r\n` + headerText.split('\r\n').slice(1).join('\r\n'));
            if (pending.length) local.write(pending);
            stats.direct += 1;
            pipeBoth(client, local);
          });
          local.once('error', (err) => {
            stats.failed += 1;
            logger.warn(`本地直连失败 ${host}:${port}: ${err.message}`);
            client.end(`HTTP/1.1 502 Bad Gateway\r\n\r\n`);
          });
          return;
        }

        const upstreamSocket = await openUpstreamTunnel(config, logger, host, port);

        if (isConnect) {
          client.write('HTTP/1.1 200 Connection Established\r\n\r\n');
        } else {
          // plain HTTP：把绝对地址改写成 origin-form 再发，剩下的头原样透传
          const headerLines = headerText.split('\r\n');
          headerLines[0] = `${method} ${originPath} HTTP/1.1`;
          upstreamSocket.write(headerLines.join('\r\n'));
        }
        if (pending.length) upstreamSocket.write(pending);

        client.on('data', (chunk) => (stats.bytesUp += chunk.length));
        upstreamSocket.on('data', (chunk) => (stats.bytesDown += chunk.length));
        stats.tunneled += 1;
        logger.debug(`${method} ${host}:${port} -> ${config.proxy.type} ${config.proxy.host}:${config.proxy.port}`);
        pipeBoth(client, upstreamSocket);
      })
      .catch((err) => {
        // Chromium 启动时会先连一下代理做可达性探测，然后不发任何数据直接断开，
        // 这类“空连接”属正常现象，不值得报警。
        if (err instanceof EarlyCloseError) {
          logger.debug(`客户端未发送请求即断开（探测连接）`);
          return;
        }
        stats.failed += 1;
        logger.warn(`请求失败 [${requestLine || '未解析'}]: ${err.message}`);
        try {
          client.end('HTTP/1.1 502 Bad Gateway\r\n\r\n');
        } catch {
          /* ignore */
        }
      });
  });

  const port = options.port ?? config.bridge.port;
  const host = config.bridge.host || '127.0.0.1';

  await new Promise((resolve, reject) => {
    server.once('error', (err) => {
      if (err.code === 'EADDRINUSE') {
        reject(new Error(`端口 ${port} 已被占用：可能已有一个 DSH-Proxy 在运行，改 config.bridge.port`));
      } else {
        reject(err);
      }
    });
    server.listen(port, host, resolve);
  });

  logger.info(
    `桥已启动 http://${host}:${port} -> ${config.proxy.type} ${config.proxy.host}:${config.proxy.port}` +
      `，配置 ${configPath}`,
  );

  return {
    server,
    port,
    host,
    stats,
    logger,
    config,
    configPath,
    close: () =>
      new Promise((resolve) => {
        server.close(() => resolve());
      }),
  };
}

// ---------------------------------------------------------------- CLI 入口
const isMain = process.argv[1] && path.resolve(process.argv[1]) === path.resolve(fileURLToPath(import.meta.url));

if (isMain) {
  const args = process.argv.slice(2);
  const configArgIndex = args.indexOf('--config');
  const portArgIndex = args.indexOf('--port');
  let bridge;
  try {
    bridge = await createBridge({
      configPath: configArgIndex >= 0 ? args[configArgIndex + 1] : undefined,
      port: portArgIndex >= 0 ? Number(args[portArgIndex + 1]) : undefined,
    });
  } catch (err) {
    console.error(`[dsh-proxy bridge] 启动失败: ${err.message}`);
    process.exit(1);
  }

  // 供启动器解析实际监听端口
  console.log(`BRIDGE_READY ${bridge.host}:${bridge.port}`);
  const shutdown = async () => {
    const { stats } = bridge;
    bridge.logger.info(
      `桥退出：连接 ${stats.total}（代理 ${stats.tunneled} / 直连 ${stats.direct} / 失败 ${stats.failed}），` +
        `上行 ${stats.bytesUp} B，下行 ${stats.bytesDown} B`,
    );
    await bridge.close();
    process.exit(0);
  };
  process.on('SIGINT', shutdown);
  process.on('SIGTERM', shutdown);
  process.on('SIGHUP', shutdown);
  // 可选：父进程（启动器）退出后自动收摊，避免留下孤儿进程
  if (args.includes('--watch-stdin')) {
    process.stdin.on('end', shutdown);
    process.stdin.resume();
  }
}
