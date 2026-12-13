// A server for test/web/fetch_node.pmr: prints its port, then answers /state and echoes /cmd.
//   node test/web/fetch_server.mjs
import http from 'node:http';

const server = http.createServer((req, res) => {
	const parts = [];
	req.on('data', (b) => parts.push(b));
	req.on('end', () => {
		if (req.url === '/state') { res.writeHead(200, { 'Content-Type': 'application/json' }); res.end('{"jobs":3}'); return; }
		if (req.url === '/cmd') {
			res.writeHead(200, { 'Content-Type': 'text/plain' });
			res.end(`${req.method} ${req.headers['content-type']} ${Buffer.concat(parts)}`);
			return;
		}
		res.writeHead(404); res.end();
	});
});
server.listen(0, '127.0.0.1', () => console.log(server.address().port));
