// Standalone Vision integration test; run via modern_rendering_smoke.sh in Xvfb.
const assert = require('node:assert/strict');
const net = require('node:net');
const {execFileSync} = require('node:child_process');
const fs = require('node:fs');
const path = require('node:path');
const puppeteer = require(process.env.TORCH_PUPPETEER || 'puppeteer');

const [vision, consolePort, gamePid, root] = process.argv.slice(2);
const delay = ms => new Promise(resolve => setTimeout(resolve, ms));
const must = async (test, detail) => {
    for (let n = 0; n < 160; n++) {
        if (test()) return;
        await delay(125);
    }
    throw Error(detail());
};

(async () => {
    const terminal = net.createConnection({host: '127.0.0.1', port: Number(consolePort)});
    let transcript = '';
    let netError;
    terminal.on('data', data => { transcript += data.toString(); });
    terminal.on('error', error => { netError = error; });
    let browser;
    try {
        await must(() => netError || transcript.includes('Enter Password:'), () => 'No fixture console');
        if (netError) throw netError;
        terminal.write('render-stack-fixture\r\n');
        await must(() => transcript.includes('% '), () => 'Could not authenticate fixture console');
        let counter = 0;
        const command = async cs => {
            const marker = 'RENDER_STACK_ACK_' + ++counter + '_';
            terminal.write(cs + ' echo("' + marker + '");\r\n');
            await must(() => transcript.includes(marker + '\x00'), () => transcript.slice(-1500));
        };
        const nativeShot = async name => {
            const target = path.join(root, 'out', name + '.png');
            await command('screenShot("' + name + '.png");');
            await must(() => fs.existsSync(target), () => 'Native screenshot not written: ' + target);
            const png = fs.readFileSync(target);
            assert.equal(png.subarray(12, 16).toString(), 'IHDR');
            assert(png.length > 15_000, 'Native screenshot appears blank');
            return [png.readUInt32BE(16), png.readUInt32BE(20)];
        };
        browser = await puppeteer.launch({headless: true, args: [
            '--disable-background-networking', '--enable-unsafe-swiftshader',
            '--use-angle=swiftshader', '--disable-dev-shm-usage',
        ]});
        const page = await browser.newPage();
        const errors = [];
        page.on('pageerror', error => errors.push(String(error)));
        page.on('console', msg => {
            if (msg.text().startsWith('GLERR') ||
                (msg.type() === 'error' && !msg.location().url.endsWith('/favicon.ico')))
                errors.push(msg.text());
        });
        await page.evaluateOnNewDocument(() => {
            const send = WebSocket.prototype.send;
            let hold = false, held;
            WebSocket.prototype.send = function(data) {
                if (hold && typeof data === 'string' && JSON.parse(data).t === 'renderAck') {
                    held = [this, data];
                    return;
                }
                return send.call(this, data);
            };
            window.holdRenderAck = value => {
                hold = value;
                if (!hold && held) {
                    if (held[0].readyState === WebSocket.OPEN) send.call(...held);
                    held = undefined;
                }
                return window.__torchPlayer?.stats.frames || 0;
            };

            const gl = WebGL2RenderingContext.prototype;
            const locations = new WeakMap(), programs = new WeakMap();
            const get = gl.getUniformLocation, use = gl.useProgram;
            const latest = window.renderStackTrace = {};
            let current = null, index = -1;
            gl.getUniformLocation = function(program, name) {
                const loc = get.call(this, program, name);
                if (loc) {
                    if (!programs.has(program)) programs.set(program, {});
                    locations.set(loc, [programs.get(program), name]);
                }
                return loc;
            };
            gl.useProgram = function(program) {
                current = program && programs.get(program);
                return use.call(this, program);
            };
            for (const method of ['uniform1iv', 'uniform1fv', 'uniform4fv']) {
                const fn = gl[method];
                gl[method] = function(loc, values, ...rest) {
                    const entry = locations.get(loc);
                    if (entry) entry[0][entry[1]] = values[entry[1] === 'uModernCanopy' ? 3 : 0];
                    return fn.call(this, loc, values, ...rest);
                };
            }
            for (const method of ['uniform1i', 'uniform1f']) {
                const fn = gl[method];
                gl[method] = function(loc, value, ...rest) {
                    const entry = locations.get(loc);
                    if (entry) entry[0][entry[1]] = value;
                    return fn.call(this, loc, value, ...rest);
                };
            }
            const uniform4f = gl.uniform4f;
            gl.uniform4f = function(loc, x, y, z, w) {
                const entry = locations.get(loc);
                if (entry) entry[0][entry[1]] = entry[1] === 'uModernCanopy' ? w : x;
                return uniform4f.call(this, loc, x, y, z, w);
            };
            for (const method of ['drawElements', 'drawArrays', 'drawArraysInstanced']) {
                const fn = gl[method];
                gl[method] = function(...args) {
                    const frame = window.__torchPlayer?.stats.frames || 0;
                    if (index !== frame) {
                        index = frame;
                        latest[frame] = {};
                        delete latest[frame - 18];
                    }
                    const trace = latest[frame], d = current || {};
                    for (const [key, value] of Object.entries({
                        sky: d.uModernSky, terrain: d.uModernLighting, relief: d.uSurfaceMask,
                        litSky: d.uLitClouds,
                        water: d.uModernWater, interiors: d.uModernInterior, fog: d.uShadowedFog,
                        wet: d.uWeatherWet, trees: d.uModernCanopy,
                        grass: method === 'drawArraysInstanced' && args[2] === 36 && args[3] > 0,
                        post: method === 'drawArrays' && args[2] === 3 && d.uStage === 2,
                    })) if (value > 0) trace[key] = true;
                    return fn.apply(this, args);
                };
            }
        });
        const url = 'http://127.0.0.1:' + vision + '/play.html' +
            (process.env.TORCH_VISION_DEBUG === '1' ? '?debug' : '');
        await page.goto(url);
        const features = ['sky', 'litSky', 'terrain', 'relief', 'water', 'interiors', 'fog', 'wet', 'trees', 'grass', 'post'];
        const currentFrame = () => page.evaluate(() => window.__torchPlayer?.stats.frames || 0);
        const requireFrames = async (label, after, enabled, width, height) => {
            const handle = await page.waitForFunction((after, enabled, width, height, features) => {
                const p = window.__torchPlayer, canvas = document.getElementById('c');
                if (!p || canvas.width !== width || canvas.height !== height) return false;
                const index = p.stats.frames;
                if (index < after + 3) return false;
                const ok = [index - 1, index - 2].every(k => {
                    const recorded = window.renderStackTrace[k];
                    return recorded && features.every(name => !!recorded[name] === enabled);
                });
                return ok ? {stats: p.stats, trace: window.renderStackTrace[index - 1], width, height} : false;
            }, {polling: 250, timeout: Number(process.env.TORCH_VISION_TIMEOUT_MS || 65_000)},
            after, enabled, width, height, features).catch(async err => {
                throw Error(label + ': ' + err.message + '\n' + JSON.stringify(
                    await page.evaluate(() => ({trace: window.renderStackTrace, stats: window.__torchPlayer?.stats,
                        size: [document.getElementById('c').width, document.getElementById('c').height]}))) +
                    '\n' + errors.slice(0, 6).join('\n'));
            });
            const result = await handle.jsonValue();
            await handle.dispose();
            assert.equal(result.stats.glErrors, 0, errors.slice(0, 8).join('\n'));
            assert.deepEqual(errors, []);
            console.log(label, JSON.stringify(result));
        };
        const requireFeatureState = async (label, after, feature, enabled) => {
            const handle = await page.waitForFunction((after, feature, enabled) => {
                const p = window.__torchPlayer;
                if (!p || p.stats.frames < after + 3) return false;
                const indices = [p.stats.frames - 1, p.stats.frames - 2];
                const ok = indices.every(k => {
                    const frame = window.renderStackTrace[k];
                    return frame && !!frame[feature] === enabled;
                });
                return ok ? {stats: p.stats, trace: window.renderStackTrace[indices[0]]} : false;
            }, {polling: 250, timeout: Number(process.env.TORCH_VISION_TIMEOUT_MS || 65_000)},
            after, feature, enabled);
            const result = await handle.jsonValue();
            await handle.dispose();
            assert.equal(result.stats.glErrors, 0, errors.slice(0, 8).join('\n'));
            assert.deepEqual(errors, []);
            console.log(label, JSON.stringify(result));
        };
        await requireFrames('Late join, all effects', 0, true, 800, 540);
        assert.deepEqual(await nativeShot('stack-modern'), [800, 540]);

        // Simulate a viewer whose WebGL consumer temporarily stops advancing.
        // The host must not keep queueing every frame just because TCP is free.
        let before = await page.evaluate(() => window.holdRenderAck(true));
        await command('stackRenderMode(0);');
        assert(transcript.includes('STACK_MODE_0\x00'), transcript.slice(-1000));
        await delay(1600);
        const stalledFrames = await currentFrame() - before;
        assert(stalledFrames <= 3, 'Unbounded browser draw backlog: ' + stalledFrames);
        before = await page.evaluate(() => window.holdRenderAck(false));
        await requireFrames('Classic master switch', before, false, 800, 540);
        assert.deepEqual(await nativeShot('stack-classic'), [800, 540]);

        before = await currentFrame();
        await command('stackRenderMode(1);');
        assert(transcript.includes('STACK_MODE_1\x00'), transcript.slice(-1000));
        await requireFrames('Back to Modern', before, true, 800, 540);

        before = await currentFrame();
        await command('$pref::Torch::SkyRendering = "original";');
        await requireFeatureState('Original sky mode', before, 'sky', false);
        before = await currentFrame();
        await command('$pref::Torch::SkyRendering = "exposure";');
        await requireFeatureState('Exposure sky mode', before, 'litSky', false);
        before = await currentFrame();
        await command('$pref::Torch::SkyRendering = "lit";');
        await requireFeatureState('Lit clouds sky mode', before, 'litSky', true);

        before = await currentFrame();
        await command('$pref::Torch::ModernWater = 0;');
        await requireFeatureState('Modern water disabled', before, 'water', false);
        before = await currentFrame();
        await command('$pref::Torch::ModernWater = 1;');
        await requireFeatureState('Modern water restored', before, 'water', true);

        before = await currentFrame();
        await command('$pref::Torch::ModernRain = 0;');
        await requireFeatureState('Modern rain disabled', before, 'wet', false);
        before = await currentFrame();
        await command('$pref::Torch::ModernRain = 1;');
        await requireFeatureState('Modern rain restored', before, 'wet', true);

        before = await currentFrame();
        await command('$pref::Torch::SunStrength = 0; $pref::Torch::SkyStrength = 0; ' +
            '$pref::Torch::HorizonAtmosphere = 0; $pref::Torch::CloudShadowStrength = 0; ' +
            '$pref::Torch::SunHazeStrength = 0; $pref::Torch::FogShadowStrength = 0; ' +
            '$pref::Torch::FogVariation = 0; $pref::Torch::ExteriorLightmapFill = 0; ' +
            '$pref::Torch::ExteriorFixtureGlow = 0; $pref::Torch::RockEdgeBlending = 0; ' +
            '$pref::Torch::RockEdgeAngle = 1; $pref::Torch::RockEdgeWidthCm = 1;');
        await requireFrames('MapGenius lighting controls at minimum', before, true, 800, 540);
        before = await currentFrame();
        await command('$pref::Torch::SunStrength = 2; $pref::Torch::SkyStrength = 2; ' +
            '$pref::Torch::HorizonAtmosphere = 1; $pref::Torch::CloudShadowStrength = 1; ' +
            '$pref::Torch::SunHazeStrength = 1; $pref::Torch::FogShadowStrength = 1; ' +
            '$pref::Torch::FogVariation = 1; $pref::Torch::ExteriorLightmapFill = 2; ' +
            '$pref::Torch::ExteriorFixtureGlow = 2; $pref::Torch::RockEdgeBlending = 1; ' +
            '$pref::Torch::RockEdgeAngle = 179; $pref::Torch::RockEdgeWidthCm = 50;');
        await requireFrames('MapGenius lighting controls at maximum', before, true, 800, 540);
        before = await currentFrame();
        await command('$pref::Torch::SunStrength = 1.5; $pref::Torch::SkyStrength = 1.5; ' +
            '$pref::Torch::HorizonAtmosphere = 0.5; $pref::Torch::CloudShadowStrength = 0.5; ' +
            '$pref::Torch::SunHazeStrength = 0.5; $pref::Torch::FogShadowStrength = 0.5; ' +
            '$pref::Torch::FogVariation = 0.5; $pref::Torch::ExteriorLightmapFill = 1; ' +
            '$pref::Torch::ExteriorFixtureGlow = 0.5; $pref::Torch::RockEdgeBlending = 1; ' +
            '$pref::Torch::RockEdgeAngle = 150; $pref::Torch::RockEdgeWidthCm = 50;');
        await requireFrames('MapGenius lighting defaults restored', before, true, 800, 540);

        const win = execFileSync('xdotool', ['search', '--onlyvisible', '--pid', gamePid], {encoding: 'utf8'}).trim().split('\n')[0];
        before = await currentFrame();
        execFileSync('xdotool', ['windowsize', '--sync', win, '715', '503'], {timeout: 5000});
        await requireFrames('Resized Modern', before, true, 715, 503);
        assert.deepEqual(await nativeShot('stack-resized'), [715, 503]);

        // Opening the developer panel switches Vision to an offscreen scene
        // target. Both the post pass and the browser must follow that target.
        before = await currentFrame();
        await command('devpanel("on");');
        await requireFrames('With developer panel open', before, true, 355, 303);
    } finally {
        terminal.destroy();
        if (browser) await browser.close();
    }
})().catch(error => { console.error(error); process.exitCode = 1; });
