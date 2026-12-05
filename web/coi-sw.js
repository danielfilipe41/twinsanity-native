// Cross-origin isolation for a host that cannot send the headers itself (GitHub Pages): the page's threaded build (game-mt.js)
// needs SharedArrayBuffer, which a browser only gives a page served with Cross-Origin-Opener-Policy: same-origin and
// Cross-Origin-Embedder-Policy: require-corp. This worker adds both to the page's own documents and scripts as they come from the
// network, nothing else: the wasm, the disc's chunks and the fonts pass by untouched, and nothing is cached here. The page
// (shell.html) registers it and reloads once so the document arrives with the headers; tools/web_host.py sends them itself.
self.addEventListener('install', () => self.skipWaiting());
self.addEventListener('activate', (event) => event.waitUntil(self.clients.claim()));

self.addEventListener('fetch', (event) => {
    const request = event.request;
    // A request the browser may only answer from its cache (devtools' own) is not this worker's
    if (request.cache === 'only-if-cached' && request.mode !== 'same-origin') {
        return;
    }
    if (new URL(request.url).origin !== self.location.origin) {
        return;
    }
    // Only what the policies are read from: the page itself and the scripts its workers and worklets run
    const destination = request.destination;
    if (request.mode !== 'navigate' && destination !== 'script' && destination !== 'worker' &&
        destination !== 'sharedworker' && destination !== 'audioworklet') {
        return;
    }

    event.respondWith(fetch(request).then((response) => {
        if (response.status === 0) {
            return response;
        }
        const headers = new Headers(response.headers);
        headers.set('Cross-Origin-Opener-Policy', 'same-origin');
        headers.set('Cross-Origin-Embedder-Policy', 'require-corp');
        headers.set('Cross-Origin-Resource-Policy', 'same-origin');
        return new Response(response.body, { status: response.status, statusText: response.statusText, headers });
    }));
});
