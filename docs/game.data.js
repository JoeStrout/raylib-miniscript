
  var Module = typeof Module != 'undefined' ? Module : {};

  if (!Module['expectedDataFileDownloads']) Module['expectedDataFileDownloads'] = 0;
  Module['expectedDataFileDownloads']++;
  (() => {
    // Do not attempt to redownload the virtual filesystem data when in a pthread or a Wasm Worker context.
    var isPthread = typeof ENVIRONMENT_IS_PTHREAD != 'undefined' && ENVIRONMENT_IS_PTHREAD;
    var isWasmWorker = typeof ENVIRONMENT_IS_WASM_WORKER != 'undefined' && ENVIRONMENT_IS_WASM_WORKER;
    if (isPthread || isWasmWorker) return;
    async function loadPackage(metadata) {

      var PACKAGE_PATH = '';
      if (typeof window === 'object') {
        PACKAGE_PATH = window['encodeURIComponent'](window.location.pathname.substring(0, window.location.pathname.lastIndexOf('/')) + '/');
      } else if (typeof process === 'undefined' && typeof location !== 'undefined') {
        // web worker
        PACKAGE_PATH = encodeURIComponent(location.pathname.substring(0, location.pathname.lastIndexOf('/')) + '/');
      }
      var PACKAGE_NAME = 'docs/game.data';
      var REMOTE_PACKAGE_BASE = 'game.data';
      var REMOTE_PACKAGE_NAME = Module['locateFile'] ? Module['locateFile'](REMOTE_PACKAGE_BASE, '') : REMOTE_PACKAGE_BASE;
      var REMOTE_PACKAGE_SIZE = metadata['remote_package_size'];

      async function fetchRemotePackage(packageName, packageSize) {
        
        if (!Module['dataFileDownloads']) Module['dataFileDownloads'] = {};
        try {
          var response = await fetch(packageName);
        } catch (e) {
          throw new Error(`Network Error: ${packageName}`, {e});
        }
        if (!response.ok) {
          throw new Error(`${response.status}: ${response.url}`);
        }

        const chunks = [];
        const headers = response.headers;
        const total = Number(headers.get('Content-Length') || packageSize);
        let loaded = 0;

        Module['setStatus'] && Module['setStatus']('Downloading data...');
        const reader = response.body.getReader();

        while (1) {
          var {done, value} = await reader.read();
          if (done) break;
          chunks.push(value);
          loaded += value.length;
          Module['dataFileDownloads'][packageName] = {loaded, total};

          let totalLoaded = 0;
          let totalSize = 0;

          for (const download of Object.values(Module['dataFileDownloads'])) {
            totalLoaded += download.loaded;
            totalSize += download.total;
          }

          Module['setStatus'] && Module['setStatus'](`Downloading data... (${totalLoaded}/${totalSize})`);
        }

        const packageData = new Uint8Array(chunks.map((c) => c.length).reduce((a, b) => a + b, 0));
        let offset = 0;
        for (const chunk of chunks) {
          packageData.set(chunk, offset);
          offset += chunk.length;
        }
        return packageData.buffer;
      }

      var fetchPromise;
      var fetched = Module['getPreloadedPackage']?.(REMOTE_PACKAGE_NAME, REMOTE_PACKAGE_SIZE);

      if (!fetched) {
        // Note that we don't use await here because we want to execute the
        // the rest of this function immediately.
        fetchPromise = fetchRemotePackage(REMOTE_PACKAGE_NAME, REMOTE_PACKAGE_SIZE);
      }

    async function runWithFS(Module) {

      function assert(check, msg) {
        if (!check) throw new Error(msg);
      }
Module['FS_createPath']("/", "assets", true, true);
Module['FS_createPath']("/assets", "lib", true, true);
Module['FS_createPath']("/assets", "shaders", true, true);
Module['FS_createPath']("/assets", "sounds", true, true);

      for (var file of metadata['files']) {
        var name = file['filename']
        Module['addRunDependency'](`fp ${name}`);
      }

      async function processPackageData(arrayBuffer) {
        assert(arrayBuffer, 'Loading data file failed.');
        assert(arrayBuffer.constructor.name === ArrayBuffer.name, 'bad input to processPackageData ' + arrayBuffer.constructor.name);
        var byteArray = new Uint8Array(arrayBuffer);
        var curr;
        // Reuse the bytearray from the XHR as the source for file reads.
          for (var file of metadata['files']) {
            var name = file['filename'];
            var data = byteArray.subarray(file['start'], file['end']);
            // canOwn this data in the filesystem, it is a slice into the heap that will never change
          Module['FS_createDataFile'](name, null, data, true, true, true);
          Module['removeRunDependency'](`fp ${name}`);
          }
          Module['removeRunDependency']('datafile_docs/game.data');
      }
      Module['addRunDependency']('datafile_docs/game.data');

      if (!Module['preloadResults']) Module['preloadResults'] = {};

      Module['preloadResults'][PACKAGE_NAME] = {fromCache: false};
      if (!fetched) {
        fetched = await fetchPromise;
      }
      processPackageData(fetched);

    }
    if (Module['calledRun']) {
      runWithFS(Module);
    } else {
      if (!Module['preRun']) Module['preRun'] = [];
      Module['preRun'].push(runWithFS); // FS is not initialized yet, wait for it
    }

    }
    loadPackage({"files": [{"filename": "/assets/AZNet.ms", "start": 0, "end": 6434}, {"filename": "/assets/Asteroids-2X.png", "start": 6434, "end": 199765}, {"filename": "/assets/C4.ms", "start": 199765, "end": 201937}, {"filename": "/assets/MCTS.ms", "start": 201937, "end": 208181}, {"filename": "/assets/Merkin.ttf", "start": 208181, "end": 294477}, {"filename": "/assets/Sprite.ms", "start": 294477, "end": 295215}, {"filename": "/assets/Wumpus.png", "start": 295215, "end": 311854}, {"filename": "/assets/angryBalls.ms", "start": 311854, "end": 325810}, {"filename": "/assets/asteroids.ms", "start": 325810, "end": 336568}, {"filename": "/assets/az_c4.msmx", "start": 336568, "end": 5084628}, {"filename": "/assets/basic.ms", "start": 5084628, "end": 5086775}, {"filename": "/assets/breakout.ms", "start": 5086775, "end": 5095779}, {"filename": "/assets/connect4.ms", "start": 5095779, "end": 5105131}, {"filename": "/assets/digits.png", "start": 5105131, "end": 5109612}, {"filename": "/assets/diskdrop.ms", "start": 5109612, "end": 5112926}, {"filename": "/assets/fireworks.ms", "start": 5112926, "end": 5123685}, {"filename": "/assets/highdpi_demo.ms", "start": 5123685, "end": 5128272}, {"filename": "/assets/joystickDemo.ms", "start": 5128272, "end": 5131007}, {"filename": "/assets/lib/dateTime.ms", "start": 5131007, "end": 5135102}, {"filename": "/assets/lib/grfon.ms", "start": 5135102, "end": 5154361}, {"filename": "/assets/lib/importUtil.ms", "start": 5154361, "end": 5155545}, {"filename": "/assets/lib/json.ms", "start": 5155545, "end": 5172897}, {"filename": "/assets/lib/listUtil.ms", "start": 5172897, "end": 5191852}, {"filename": "/assets/lib/mapUtil.ms", "start": 5191852, "end": 5198334}, {"filename": "/assets/lib/mathUtil.ms", "start": 5198334, "end": 5234486}, {"filename": "/assets/lib/matrixUtil.ms", "start": 5234486, "end": 5269077}, {"filename": "/assets/lib/pathUtil.ms", "start": 5269077, "end": 5278869}, {"filename": "/assets/lib/stringUtil.ms", "start": 5278869, "end": 5304324}, {"filename": "/assets/lib/tsv.ms", "start": 5304324, "end": 5310453}, {"filename": "/assets/lifeDemo.ms", "start": 5310453, "end": 5317919}, {"filename": "/assets/main.ms", "start": 5317919, "end": 5325133}, {"filename": "/assets/metaballDemo.ms", "start": 5325133, "end": 5328015}, {"filename": "/assets/modelsDemo.ms", "start": 5328015, "end": 5333759}, {"filename": "/assets/physics.ms", "start": 5333759, "end": 5365359}, {"filename": "/assets/physicsDemo.ms", "start": 5365359, "end": 5370800}, {"filename": "/assets/physicsFallback.ms", "start": 5370800, "end": 5397318}, {"filename": "/assets/sandDemo.ms", "start": 5397318, "end": 5404068}, {"filename": "/assets/shaderDemo.ms", "start": 5404068, "end": 5406801}, {"filename": "/assets/shaders/fireShader.fs", "start": 5406801, "end": 5408697}, {"filename": "/assets/shaders/lambert.fs", "start": 5408697, "end": 5409148}, {"filename": "/assets/shaders/lambert.vs", "start": 5409148, "end": 5409560}, {"filename": "/assets/shaders/metaballs.fs", "start": 5409560, "end": 5411378}, {"filename": "/assets/shaders/plasmaShader.fs", "start": 5411378, "end": 5412340}, {"filename": "/assets/shaders/sandDisplay.fs", "start": 5412340, "end": 5412908}, {"filename": "/assets/shaders/sandSim.fs", "start": 5412908, "end": 5416902}, {"filename": "/assets/shaders/sdf.fs", "start": 5416902, "end": 5417627}, {"filename": "/assets/sounds.ms", "start": 5417627, "end": 5420972}, {"filename": "/assets/sounds/SoundBounce.wav", "start": 5420972, "end": 5438368}, {"filename": "/assets/sounds/SoundCoin.wav", "start": 5438368, "end": 5463110}, {"filename": "/assets/sounds/SoundFallDull.wav", "start": 5463110, "end": 5546062}, {"filename": "/assets/text_font_sdf.ms", "start": 5546062, "end": 5551898}, {"filename": "/assets/trusted_browser.ms", "start": 5551898, "end": 5556370}, {"filename": "/assets/trusted_demo.ms", "start": 5556370, "end": 5560229}, {"filename": "/assets/wooble.wav", "start": 5560229, "end": 5754635}, {"filename": "/assets/zipdisk_loaders.ms", "start": 5754635, "end": 5761814}], "remote_package_size": 5761814});

  })();
