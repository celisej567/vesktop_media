// Sample inside each quarter, away from edges and the mouse pointer.
let frames = 0, matched = 0, changes = 0, previous = -1, last = 0, maxGap = 0;
const phases = new Set();

exports.observe = ({ width, height, data }) => {
    frames++;
    let phase = -1;
    for (let column = 0; column < 4; column++) {
        const x = Math.floor(width * (column + 0.5) / 4);
        const y = Math.floor(height * 0.37);
        const index = 4 * (y * width + x);
        const [r, g, b] = data.subarray(index, index + 3);
        if (g > 160 && b > 155 && r < 85 && phase === -1) phase = column;
        else if (!(r > 40 && r < 150 && g < 85 && b > 90)) return;
    }
    if (phase < 0) return;
    matched++;
    phases.add(phase);
    if (phase === previous) return;
    const now = performance.now();
    if (last) {
        changes++;
        maxGap = Math.max(maxGap, now - last);
    }
    last = now;
    previous = phase;
};

exports.verify = () => {
    maxGap = Math.max(maxGap, performance.now() - last);
    console.log("fullscreen marker:", JSON.stringify({ frames, matched, changes, maxGapMs: Math.round(maxGap) }));
    if (!frames) console.error("E_NO_FRAMES: no decoded frames");
    else if (matched < 10 || matched < frames * 0.8) console.error("E_PATTERN: missing or incorrect colors");
    else if (phases.size !== 4 || changes < 8 || maxGap >= 1500) console.error("E_FROZEN: insufficient motion or gap >= 1500 ms");
    else return true;
    return false;
};
