// The disc's reads and the page's frames, as the game's C++ sees them (--js-library, both web links). The page's own side is in
// web/shell.html (discFilesystem): it holds the chunks of the image it streams and fetches the rest.
//
// The two builds link the same objects and differ here only. The synchronous build (game.js) answers that nothing may suspend,
// and every disc read goes through the mounted file system, where a chunk the page does not hold is a blocking request on the
// page's thread. The JSPI build (game-jspi.js, -sJSPI) wraps twinsanity_disc_read in WebAssembly.Suspending: a read that needs
// a chunk fetched suspends the wasm stack, the browser goes on drawing and taking input, and the read continues when the bytes
// are in. A stack can only suspend inside a WebAssembly.promising export with no JavaScript frame between the export and the
// import, so the reads are made straight from the C++ (iso9660.cpp), never through the file system's JavaScript, and the frames'
// steps are entered through the HostWebStepAsync export (main.cpp) rather than Emscripten's main loop, which calls through the
// table. A frame's drawing runs after its step on the page's own stack (HostWebDraw): Firefox's calls out to JavaScript (every
// WebGPU call) measured ~10% dearer from a suspendable stack, and the drawing reads nothing from the disc
addToLibrary({
  // Whether this is the JSPI link
  twinsanity_jspi__sig: 'i',
  twinsanity_jspi: () => {
#if ASYNCIFY == 2
    return 1;
#else
    return 0;
#endif
  },

  // Whether the image's reads are the page's: the JSPI link, and a disc the page streams (a copied image has no chunks to wait on)
  twinsanity_disc_async__sig: 'i',
  twinsanity_disc_async: () => {
#if ASYNCIFY == 2
    return Module['twinsanityDiscRead'] ? 1 : 0;
#else
    return 0;
#endif
  },

  // The bytes the page already holds, copied into the game's memory: size when they were all there, 0 when a chunk is missing
  // (nothing is copied then), -1 when the page cannot answer for the range. Never suspends: it is the common case, and a
  // suspension costs a promise round trip even when it has nothing to wait for
  twinsanity_disc_copy__sig: 'idip',
  twinsanity_disc_copy: (offset, size, destination) => {
#if ASYNCIFY == 2
    var copy = Module['twinsanityDiscCopy'];
    return copy ? copy(offset, size, destination) : -1;
#else
    return -1;
#endif
  },

  // A read whose chunks are not all held: the page fetches them (several at once, bounded) and copies each into the game's
  // memory as it lands, and the result is the size read or -1. Suspends in the JSPI build; the C++ never calls it otherwise
  twinsanity_disc_read__sig: 'idip',
  twinsanity_disc_read__async: true,
  twinsanity_disc_read: (offset, size, destination) => {
#if ASYNCIFY == 2
    var read = Module['twinsanityDiscRead'];
    return read ? read(offset, size, destination) : Promise.resolve(-1);
#else
    return -1;
#endif
  },

  // The JSPI build's frame: Emscripten's main loop calls WebFrame (main.cpp), which calls this. The step runs in the promising
  // export so a disc read inside it can suspend, and the drawing follows once it is done. While a step is suspended the browser
  // keeps asking for frames; those are let go rather than run, since the game's step is not re-entrant. A frame that fails is
  // reported the way the main loop reports one
  twinsanity_frame_start__deps: ['$handleException'],
  twinsanity_frame_start__sig: 'v',
  twinsanity_frame_start: () => {
#if ASYNCIFY == 2
    if (Module['twinsanityFrameBusy']) {
      Module['twinsanityFramesHeld'] = (Module['twinsanityFramesHeld'] || 0) + 1;
      return;
    }
    Module['twinsanityFrameBusy'] = true;
    var fail = (error) => {
      Module['twinsanityFrameBusy'] = false;
      handleException(error);
    };
    var stepped;
    try {
      stepped = Module['_HostWebStepAsync']();
    } catch (error) {
      fail(error);
      return;
    }
    Promise.resolve(stepped).then(() => {
      try {
        Module['_HostWebDraw']();
        Module['twinsanityFramesDrawn'] = (Module['twinsanityFramesDrawn'] || 0) + 1;
      } finally {
        Module['twinsanityFrameBusy'] = false;
      }
    }).catch(fail);
#endif
  },
});
