// Run fake SFU calls in successive Node environments of a single Electron process.
"use strict";

const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const { Worker } = require("node:worker_threads");

const [, , modulePath, backend, cycles = "8"] = process.argv;
assert(modulePath && ["cuda", "vaapi"].includes(backend), "usage: repeated-receive.js <addon> <cuda|vaapi> [cycles]");
assert(Number.isInteger(Number(cycles)) && Number(cycles) >= 4, "at least four cycles are needed");
process.env.VESKTOP_MEDIA_DECODER = backend;

function sample() {
    const targets = fs.readdirSync("/proc/self/fd").flatMap(fd => {
        try { return [fs.readlinkSync(`/proc/self/fd/${fd}`)]; }
        catch (error) {
            if (error.code !== "ENOENT") throw error;
            return [];
        }
    });
    return {
        rss: process.memoryUsage.rss(),
        descriptors: targets.length,
        gpuDescriptors: targets.filter(target => /^\/dev\/(dri\/|nvidia)/.test(target)).length
    };
}

function receive(clipDir) {
    return new Promise((resolve, reject) => {
        const worker = new Worker(path.join(__dirname, "fake-sfu.js"), {
            argv: [path.resolve(modulePath), "--seconds", "2", "--recv-video", "H264", "--multi-receive",
                "--second-size", "1280x720", "--clip-dir", clipDir],
            env: { ...process.env, VESKTOP_MEDIA_DECODER: backend, VESKTOP_MEDIA_TEST_PACKED_FORMAT: "NV12",
                VESKTOP_MEDIA_TEST_PACKED_FORMAT_SECOND: "NV12", VESKTOP_MEDIA_TEST_READBACK: "nv12" },
            stdout: true,
            stderr: true
        });
        let output = "";
        worker.stdout.on("data", data => { output += data; });
        worker.stderr.on("data", data => { output += data; });
        worker.once("error", reject);
        worker.once("exit", code => {
            const decoders = [...output.matchAll(/"decoder":"([^"]+)"/g)].map(match => match[1]);
            if (code || decoders.length < 2 || decoders.some(name => name !== `FFmpeg ${backend}`)) {
                reject(new Error(`Unexpected receive result (${code}, ${decoders}):\n${output}`));
                return;
            }
            resolve();
        });
    });
}

async function main() {
    const clipDir = fs.mkdtempSync(path.join(process.cwd(), "receive-clips-"));
    try {
        const results = [];
        for (let cycle = 1; cycle <= Number(cycles); cycle++) {
            await receive(clipDir);
            const resources = sample();
            results.push(resources);
            console.log(JSON.stringify({ cycle, backend, ...resources }));
        }
        // The FFmpeg driver can keep process-wide descriptors after its first initialization.
        const steady = results.slice(2);
        assert(steady.every(value => value.gpuDescriptors === steady[0].gpuDescriptors), "GPU descriptors accumulated");
        assert(steady.at(-1).descriptors <= steady[0].descriptors, "descriptors accumulated");
    } finally {
        fs.rmSync(clipDir, { recursive: true });
    }
}

main().catch(error => { console.error(error); process.exitCode = 1; });
