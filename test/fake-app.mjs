/**
 * 测试用的“假 DSH”：只验证启动器有没有把代理环境变量传给子进程，
 * 以及关掉它之后代理桥会不会被正确回收。
 */
const proxy = process.env.HTTPS_PROXY ?? '(未设置)';
console.log(`[fake-dsh] HTTPS_PROXY=${proxy}`);
console.log(`[fake-dsh] NODE_USE_ENV_PROXY=${process.env.NODE_USE_ENV_PROXY ?? '(未设置)'}`);
console.log(`[fake-dsh] argv=${process.argv.slice(2).join(' ') || '(空)'}`);

try {
  const response = await fetch('https://api.github.com/zen', { signal: AbortSignal.timeout(15000) });
  const text = (await response.text()).replace(/\s+/g, ' ');
  console.log(`[fake-dsh] 远程请求成功: ${response.status} ${text}`);
  process.exit(0);
} catch (err) {
  console.log(`[fake-dsh] 远程请求失败: ${err.message}`);
  process.exit(1);
}
