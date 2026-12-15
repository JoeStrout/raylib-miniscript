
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
    loadPackage({"files": [{"filename": "/assets/AZNet.ms", "start": 0, "end": 6434}, {"filename": "/assets/Asteroids-2X.png", "start": 6434, "end": 199765}, {"filename": "/assets/C4.ms", "start": 199765, "end": 201937}, {"filename": "/assets/MCTS.ms", "start": 201937, "end": 208181}, {"filename": "/assets/Merkin.ttf", "start": 208181, "end": 294477}, {"filename": "/assets/Sprite.ms", "start": 294477, "end": 295215}, {"filename": "/assets/Wumpus.png", "start": 295215, "end": 311854}, {"filename": "/assets/angryBalls.ms", "start": 311854, "end": 325810}, {"filename": "/assets/asteroids.ms", "start": 325810, "end": 336568}, {"filename": "/assets/az_c4.msmx", "start": 336568, "end": 5084628}, {"filename": "/assets/basic.ms", "start": 5084628, "end": 5086775}, {"filename": "/assets/breakout.ms", "start": 5086775, "end": 5095779}, {"filename": "/assets/callback_smoke.ms", "start": 5095779, "end": 5099136}, {"filename": "/assets/connect4.ms", "start": 5099136, "end": 5108488}, {"filename": "/assets/digits.png", "start": 5108488, "end": 5112969}, {"filename": "/assets/diskdrop.ms", "start": 5112969, "end": 5116283}, {"filename": "/assets/fireworks.ms", "start": 5116283, "end": 5127042}, {"filename": "/assets/highdpi_demo.ms", "start": 5127042, "end": 5131629}, {"filename": "/assets/joystickDemo.ms", "start": 5131629, "end": 5134364}, {"filename": "/assets/lib/dateTime.ms", "start": 5134364, "end": 5138459}, {"filename": "/assets/lib/grfon.ms", "start": 5138459, "end": 5154048}, {"filename": "/assets/lib/importUtil.ms", "start": 5154048, "end": 5155232}, {"filename": "/assets/lib/json.ms", "start": 5155232, "end": 5172584}, {"filename": "/assets/lib/listUtil.ms", "start": 5172584, "end": 5191539}, {"filename": "/assets/lib/mapUtil.ms", "start": 5191539, "end": 5198021}, {"filename": "/assets/lib/mathUtil.ms", "start": 5198021, "end": 5233648}, {"filename": "/assets/lib/matrixUtil.ms", "start": 5233648, "end": 5268281}, {"filename": "/assets/lib/pathUtil.ms", "start": 5268281, "end": 5278073}, {"filename": "/assets/lib/stringUtil.ms", "start": 5278073, "end": 5303528}, {"filename": "/assets/lib/tsv.ms", "start": 5303528, "end": 5309657}, {"filename": "/assets/lifeDemo.ms", "start": 5309657, "end": 5317123}, {"filename": "/assets/main.ms", "start": 5317123, "end": 5324340}, {"filename": "/assets/matrix_numpy_test.ms", "start": 5324340, "end": 5459739}, {"filename": "/assets/matrix_test.ms", "start": 5459739, "end": 5530411}, {"filename": "/assets/metaballDemo.ms", "start": 5530411, "end": 5533293}, {"filename": "/assets/physics.ms", "start": 5533293, "end": 5564893}, {"filename": "/assets/physicsBench.ms", "start": 5564893, "end": 5570211}, {"filename": "/assets/physicsDemo.ms", "start": 5570211, "end": 5575652}, {"filename": "/assets/physicsFallback.ms", "start": 5575652, "end": 5602195}, {"filename": "/assets/raymath_smoke.ms", "start": 5602195, "end": 5607234}, {"filename": "/assets/rmodels_smoke.ms", "start": 5607234, "end": 5613006}, {"filename": "/assets/rtext_smoke.ms", "start": 5613006, "end": 5614355}, {"filename": "/assets/run_smoke.ms", "start": 5614355, "end": 5615160}, {"filename": "/assets/run_smoke2.ms", "start": 5615160, "end": 5616268}, {"filename": "/assets/runfunction_test.ms", "start": 5616268, "end": 5621770}, {"filename": "/assets/sandDemo.ms", "start": 5621770, "end": 5628520}, {"filename": "/assets/shaderDemo.ms", "start": 5628520, "end": 5631253}, {"filename": "/assets/shaders/fireShader.fs", "start": 5631253, "end": 5633149}, {"filename": "/assets/shaders/lambert.fs", "start": 5633149, "end": 5633600}, {"filename": "/assets/shaders/lambert.vs", "start": 5633600, "end": 5634012}, {"filename": "/assets/shaders/metaballs.fs", "start": 5634012, "end": 5635830}, {"filename": "/assets/shaders/plasmaShader.fs", "start": 5635830, "end": 5636792}, {"filename": "/assets/shaders/sandDisplay.fs", "start": 5636792, "end": 5637360}, {"filename": "/assets/shaders/sandSim.fs", "start": 5637360, "end": 5641354}, {"filename": "/assets/shaders/sdf.fs", "start": 5641354, "end": 5642079}, {"filename": "/assets/sounds.ms", "start": 5642079, "end": 5645424}, {"filename": "/assets/sounds/SoundBounce.wav", "start": 5645424, "end": 5662820}, {"filename": "/assets/sounds/SoundCoin.wav", "start": 5662820, "end": 5687562}, {"filename": "/assets/sounds/SoundFallDull.wav", "start": 5687562, "end": 5770514}, {"filename": "/assets/text_font_sdf.ms", "start": 5770514, "end": 5776350}, {"filename": "/assets/trusted_browser.ms", "start": 5776350, "end": 5780822}, {"filename": "/assets/trusted_demo.ms", "start": 5780822, "end": 5784681}, {"filename": "/assets/wooble.wav", "start": 5784681, "end": 5979087}, {"filename": "/assets/zipdisk_loaders.ms", "start": 5979087, "end": 5986266}], "remote_package_size": 5986266});

  })();
