// Speak as one of Shazbot's voices: capture the microphone while the talk button is held, turn it into 4 kHz mono PCM (the game's
// voice sample rate) and POST it in ~160 ms pieces to the aggregator, which GSM-encodes it and hands it to the chosen server or bot.
const WORKLET = `class Tap extends AudioWorkletProcessor {
  process(inputs) { const ch = inputs[0] && inputs[0][0]; if (ch) this.port.postMessage(ch.slice(0)); return true; }
}
registerProcessor('tap', Tap);`;

export function createMic() {
  let ctx = null, stream = null, node = null;
  let target = null, open = false, sending = Promise.resolve();
  let acc = 0, accN = 0, phase = 0, ratio = 12;            // box-filter decimation to 4 kHz
  let pending = new Int16Array(0);
  const status = { onStatus: () => {}, level: 0 };

  async function ensure() {
    if (ctx) { if (ctx.state === 'suspended') await ctx.resume(); return; }
    stream = await navigator.mediaDevices.getUserMedia({ audio: { channelCount: 1, echoCancellation: true, noiseSuppression: true, autoGainControl: true } });
    ctx = new AudioContext();
    ratio = ctx.sampleRate / 4000;
    const url = URL.createObjectURL(new Blob([WORKLET], { type: 'text/javascript' }));
    await ctx.audioWorklet.addModule(url);
    node = new AudioWorkletNode(ctx, 'tap');
    node.port.onmessage = (e) => { if (open) feed(e.data); };
    ctx.createMediaStreamSource(stream).connect(node);
  }

  function feed(samples) {
    const out = [];
    let peak = 0;
    for (let i = 0; i < samples.length; i++) {
      acc += samples[i]; accN++; phase += 1;
      if (phase >= ratio) { // one output sample per `ratio` input samples on average (ratio need not be an integer)
        phase -= ratio;
        const v = Math.max(-1, Math.min(1, acc / accN));
        peak = Math.max(peak, Math.abs(v));
        out.push(Math.round(v * 22000));
        acc = 0; accN = 0;
      }
    }
    status.level = Math.max(status.level * 0.8, peak);
    const merged = new Int16Array(pending.length + out.length);
    merged.set(pending); merged.set(out, pending.length);
    pending = merged;
    if (pending.length >= 640) flush(false);
  }

  function flush(end) {
    const body = pending; pending = new Int16Array(0);
    if (!body.length && !end) return;
    const url = `/voice?target=${encodeURIComponent(target)}&end=${end ? 1 : 0}`;
    sending = sending.then(() => fetch(url, { method: 'POST', body: body.buffer.slice(body.byteOffset, body.byteOffset + body.byteLength) }).catch(() => {}));
  }

  return {
    status,
    async press(targetKey) {
      target = targetKey;
      try { await ensure(); } catch (err) { status.onStatus(`microphone: ${err.message || err}`); return false; }
      acc = 0; accN = 0; phase = 0; pending = new Int16Array(0);
      open = true;
      return true;
    },
    release() {
      if (!open) return;
      open = false;
      flush(true);
      status.level = 0;
    },
    get active() { return open; },
  };
}
