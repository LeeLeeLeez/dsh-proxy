/**
 * 仅用于自测的最小 SOCKS5 服务端（支持 RFC1929 用户名密码）。
 * 作用：在没有真实 SOCKS5 代理时，验证 bridge.mjs 的 SOCKS5 客户端实现
 *（方法协商 / 认证 / 域名型 CONNECT / BND 解析）是否正确。
 *
 * 用法：node test/socks5-stub.mjs [port] [user] [pass]
 */
import net from 'node:net';

const port = Number(process.argv[2] ?? 19999);
const requireUser = process.argv[3] ?? '';
const requirePass = process.argv[4] ?? '';
let connections = 0;

const server = net.createServer((socket) => {
  connections += 1;
  let stage = 'greeting';
  let buffer = Buffer.alloc(0);

  const onData = (chunk) => {
    buffer = Buffer.concat([buffer, chunk]);

    if (stage === 'greeting') {
      if (buffer.length < 2) return;
      const count = buffer[1];
      if (buffer.length < 2 + count) return;
      const methods = [...buffer.subarray(2, 2 + count)];
      buffer = buffer.subarray(2 + count);
      if (requireUser && methods.includes(0x02)) {
        socket.write(Buffer.from([0x05, 0x02]));
        stage = 'auth';
      } else {
        socket.write(Buffer.from([0x05, 0x00]));
        stage = 'request';
      }
      if (buffer.length) onData(Buffer.alloc(0));
      return;
    }

    if (stage === 'auth') {
      if (buffer.length < 2) return;
      const userLen = buffer[1];
      if (buffer.length < 2 + userLen + 1) return;
      const user = buffer.subarray(2, 2 + userLen).toString();
      const passLen = buffer[2 + userLen];
      if (buffer.length < 2 + userLen + 1 + passLen) return;
      const pass = buffer.subarray(3 + userLen, 3 + userLen + passLen).toString();
      buffer = buffer.subarray(3 + userLen + passLen);
      if (user !== requireUser || pass !== requirePass) {
        socket.end(Buffer.from([0x01, 0x01]));
        return;
      }
      socket.write(Buffer.from([0x01, 0x00]));
      stage = 'request';
      if (buffer.length) onData(Buffer.alloc(0));
      return;
    }

    if (stage === 'request') {
      if (buffer.length < 5) return;
      const atyp = buffer[3];
      let host;
      let offset;
      if (atyp === 0x01) {
        host = [...buffer.subarray(4, 8)].join('.');
        offset = 8;
      } else if (atyp === 0x03) {
        const len = buffer[4];
        if (buffer.length < 5 + len + 2) return;
        host = buffer.subarray(5, 5 + len).toString();
        offset = 5 + len;
      } else {
        socket.end(Buffer.from([0x05, 0x08, 0x00, 0x01, 0, 0, 0, 0, 0, 0]));
        return;
      }
      if (buffer.length < offset + 2) return;
      const targetPort = buffer.readUInt16BE(offset);
      stage = 'tunnel';
      socket.off('data', onData);

      const upstream = net.connect({ host, port: targetPort }, () => {
        const reply = Buffer.from([0x05, 0x00, 0x00, 0x01, 0, 0, 0, 0, 0, 0]);
        socket.write(reply);
        if (buffer.length > offset + 2) upstream.write(buffer.subarray(offset + 2));
        socket.pipe(upstream);
        upstream.pipe(socket);
      });
      upstream.on('error', () => socket.destroy());
      socket.on('error', () => upstream.destroy());
    }
  };

  socket.on('data', onData);
  socket.on('error', () => {});
});

server.listen(port, '127.0.0.1', () => {
  console.error(`[socks5-stub] listening 127.0.0.1:${port} auth=${requireUser ? 'on' : 'off'}`);
});

process.on('SIGTERM', () => server.close(() => process.exit(0)));
process.on('SIGINT', () => server.close(() => process.exit(0)));
