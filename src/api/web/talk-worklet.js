// SPDX-License-Identifier: GPL-3.0-or-later
// talk-worklet.js: the microphone's samples for talking to a camera
// (live.js, docs/web.md "Talk"). Runs in the AudioWorklet: collects the
// first channel into 20 ms blocks as 16-bit PCM and posts each, with its
// level (RMS, 0..1), to the page, which sends them on the talk WebSocket.
'use strict';
class VigilTalk extends AudioWorkletProcessor {
  constructor() {
    super();
    // sampleRate is the AudioContext's (a global in the worklet's scope).
    this.n = Math.round(sampleRate / 50);
    this.buf = new Int16Array(this.n);
    this.k = 0;
    this.sum = 0;
  }
  process(inputs) {
    const ch = inputs[0] && inputs[0][0];
    if (!ch) return true;
    for (let i = 0; i < ch.length; ++i) {
      const v = Math.max(-1, Math.min(1, ch[i]));
      this.sum += v * v;
      this.buf[this.k++] = v < 0 ? v * 0x8000 : v * 0x7FFF;
      if (this.k === this.n) {
        this.port.postMessage({ pcm: this.buf.buffer, level: Math.sqrt(this.sum / this.n) }, [this.buf.buffer]);
        this.buf = new Int16Array(this.n);
        this.k = 0;
        this.sum = 0;
      }
    }
    return true;
  }
}
registerProcessor('vigil-talk', VigilTalk);
