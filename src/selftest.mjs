#!/usr/bin/env node
/**
 * DSH-Proxy 链路自检
 * 由启动器以 NODE_USE_ENV_PROXY=1 + HTTPS_PROXY=<本地桥> 的方式调用，
 * 因此这里成功 = “Node 侧确实按环境变量走了代理桥” + “桥到上游是通的”。
 *
 * 用法：node src/selftest.mjs [http://127.0.0.1:17890]
 */
const bridgeUrl = process.argv[2] ?? `http://127.0.0.1:${process.env.DSH_PROXY_BRIDGE_PORT ?? 17890}`;

const targets = [
  { url: 'https://api.github.com/zen', label: 'GitHub API' },
  { url: 'https://registry.npmmirror.com/', label: 'npmmirror' },
];

const started = Date.now();
let ok = 0;

console.log(`  走代理 : ${process.env.HTTPS_PROXY ?? '(未设置)'}`);
console.log(`  NODE_USE_ENV_PROXY=${process.env.NODE_USE_ENV_PROXY ?? '(未设置)'}`);

for (const target of targets) {
  const t0 = Date.now();
  try {
    const response = await fetch(target.url, { signal: AbortSignal.timeout(15000) });
    const body = (await response.text()).replace(/\s+/g, ' ').slice(0, 60);
    console.log(`  [OK]   ${target.label} ${response.status}  ${Date.now() - t0}ms  ${body}`);
    ok += 1;
  } catch (err) {
    console.log(`  [FAIL] ${target.label}  ${Date.now() - t0}ms  ${err.message}`);
  }
}

// 出口 IP：只有上游代理真有出口时才会和本机直连不同，用来肉眼确认“确实走了代理”
try {
  const response = await fetch('https://api.ipify.org?format=json', { signal: AbortSignal.timeout(10000) });
  const data = await response.json();
  console.log(`  出口 IP: ${data.ip}`);
} catch {
  console.log('  出口 IP: 查询失败（部分代理不转发该域名，不影响主流程）');
}

// ws / http.request 通道状态（DSH 会过滤 NODE_OPTIONS，正常情况下补丁不会加载）
const https = await import('node:https');
const patched = Boolean(https.request.__dshProxyPatched);
console.log(
  patched
    ? '  ws/http 通道: 补丁已加载（ws 也走代理）'
    : '  ws/http 通道: 补丁未加载（DSH 会过滤 NODE_OPTIONS；ws 会话中继直连，属已知边界）',
);
if (patched) {
  const t0 = Date.now();
  try {
    const status = await new Promise((resolve, reject) => {
      const timer = setTimeout(() => reject(new Error('15s 超时')), 15000);
      const request = https.get(
        { hostname: 'api.github.com', path: '/zen', headers: { 'user-agent': 'dsh-proxy-selftest' } },
        (res) => {
          clearTimeout(timer);
          res.resume();
          resolve(res.statusCode);
        },
      );
      request.on('error', (err) => {
        clearTimeout(timer);
        reject(err);
      });
    });
    console.log(`  [OK]   https.request 通道 ${status}  ${Date.now() - t0}ms`);
  } catch (err) {
    console.log(`  [FAIL] https.request 通道 ${Date.now() - t0}ms  ${err.message}`);
    ok = 0; // 补丁失效时明确判失败，避免“看起来成功实际绕过”
  }
}

console.log(`  用时 ${Date.now() - started}ms，成功 ${ok}/${targets.length}`);
process.exit(ok > 0 ? 0 : 1);
