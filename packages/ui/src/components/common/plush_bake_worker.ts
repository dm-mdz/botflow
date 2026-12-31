/**
 * BF-1060 Rank #2: Off-main-thread static plush bake via Worker + OffscreenCanvas
 * (runtime capability detection per BF-ARCH-30) with chunked main-thread fallback.
 */
import type { PlushEyeId } from './plush_presets';

export interface PlushWorkerBakePayload {
  bodyRgba: Uint8ClampedArray;
  glassesRgba?: Uint8ClampedArray | null;
  size: number;
  drawPx: number;
  eyes: readonly (readonly [number, number, number, number])[];
  eyeStyle: PlushEyeId;
}

const MAX_MAIN_BAKES_PER_FRAME = 2;
const WORKER_SCRIPT = [
  'self.onmessage=async(ev)=>{const{id,bodyBuf,glassesBuf,size,drawPx,eyes,eyeStyle}=ev.data;try{',
  'const src=new OffscreenCanvas(size,size),ctx=src.getContext("2d");if(!ctx)return self.postMessage({id,url:null});',
  'ctx.putImageData(new ImageData(new Uint8ClampedArray(bodyBuf),size,size),0,0);',
  'ctx.save();ctx.fillStyle="#16161B";ctx.strokeStyle="#16161B";ctx.lineCap="round";',
  'for(const[cx,cy,rx,ry]of eyes){if(eyeStyle==="smile"){ctx.lineWidth=Math.max(5,rx*0.7);ctx.beginPath();ctx.arc(cx,cy+ry*0.2,rx*1.15,Math.PI*1.12,Math.PI*1.88);ctx.stroke();}',
  'else{ctx.beginPath();ctx.ellipse(cx,cy,rx,ry,0,0,Math.PI*2);ctx.fill();ctx.fillStyle="#FFFFFF";ctx.beginPath();ctx.arc(cx-rx*0.28,cy-ry*0.3,Math.max(2.5,rx*0.36),0,Math.PI*2);ctx.fill();ctx.fillStyle="#16161B";}}',
  'ctx.restore();',
  'if(glassesBuf){const gc=new OffscreenCanvas(size,size),gctx=gc.getContext("2d");if(gctx){gctx.putImageData(new ImageData(new Uint8ClampedArray(glassesBuf),size,size),0,0);ctx.drawImage(gc,0,0);}}',
  'let cur=src,curW=size,curH=size;',
  'while(curW>drawPx*2||curH>drawPx*2){const nw=curW>drawPx*2?Math.max(drawPx,Math.round(curW/2)):curW,nh=curH>drawPx*2?Math.max(drawPx,Math.round(curH/2)):curH;if(nw===curW&&nh===curH)break;',
  'const st=new OffscreenCanvas(nw,nh),sctx=st.getContext("2d");if(!sctx)break;sctx.imageSmoothingEnabled=true;sctx.imageSmoothingQuality="high";sctx.drawImage(cur,0,0,curW,curH,0,0,nw,nh);cur=st;curW=nw;curH=nh;}',
  'const out=new OffscreenCanvas(drawPx,drawPx),octx=out.getContext("2d");if(!octx)return self.postMessage({id,url:null});',
  'octx.imageSmoothingEnabled=true;octx.imageSmoothingQuality="high";octx.drawImage(cur,0,0,curW,curH,0,0,drawPx,drawPx);',
  'const blob=await out.convertToBlob({type:"image/png"}),bytes=new Uint8Array(await blob.arrayBuffer());let bin="";',
  'for(let i=0;i<bytes.length;i+=0x8000)bin+=String.fromCharCode(...bytes.subarray(i,i+0x8000));',
  'self.postMessage({id,url:"data:image/png;base64,"+btoa(bin)});}catch{self.postMessage({id,url:null});}};',
].join('');

let workerInst: Worker | null = null;
let workerBlobUrl: string | null = null;
let workerFailed = false;
let reqSeq = 0;
const pendingWorker = new Map<number, (url: string | null) => void>();
const mainQueue: Array<() => void> = [];
let mainScheduled = false;

function revokeWorkerBlobUrl(): void {
  const url = workerBlobUrl;
  workerBlobUrl = null;
  if (url) URL.revokeObjectURL(url);
}

export const canUsePlushBakeWorker = (): boolean =>
  !workerFailed && typeof Worker === 'function' && typeof OffscreenCanvas === 'function' && typeof Blob === 'function' && typeof URL !== 'undefined' && typeof URL.createObjectURL === 'function';

function getWorker(): Worker | null {
  if (!canUsePlushBakeWorker()) return null;
  if (workerInst) return workerInst;
  try {
    const blobUrl = URL.createObjectURL(new Blob([WORKER_SCRIPT], { type: 'text/javascript' }));
    workerBlobUrl = blobUrl;
    const w = new Worker(blobUrl);
    w.onmessage = (ev: MessageEvent<{ id?: number; url?: string | null }>) => {
      revokeWorkerBlobUrl();
      const id = ev.data?.id;
      if (typeof id !== 'number') return;
      const resolve = pendingWorker.get(id);
      if (!resolve) return;
      pendingWorker.delete(id);
      resolve(typeof ev.data?.url === 'string' && ev.data.url ? ev.data.url : null);
    };
    w.onerror = () => {
      revokeWorkerBlobUrl();
      workerFailed = true;
      workerInst = null;
      for (const resolve of pendingWorker.values()) resolve(null);
      pendingWorker.clear();
    };
    workerInst = w;
    return w;
  } catch {
    revokeWorkerBlobUrl();
    workerFailed = true;
    return null;
  }
}

export function floatPixelsToRgbaBytes(px: Float32Array): Uint8ClampedArray {
  const bytes = new Uint8ClampedArray(px.length);
  for (let i = 0; i < px.length; i += 4) {
    bytes[i] = px[i] ?? 0;
    bytes[i + 1] = px[i + 1] ?? 0;
    bytes[i + 2] = px[i + 2] ?? 0;
    bytes[i + 3] = Math.round((px[i + 3] ?? 0) * 255);
  }
  return bytes;
}

const scheduleNext = (fn: () => void): void => {
  if (typeof requestAnimationFrame === 'function') requestAnimationFrame(() => fn());
  else setTimeout(fn, 0);
};

export function scheduleChunkedMainThreadBake<T>(task: () => T): Promise<T> {
  return new Promise<T>((resolve, reject) => {
    mainQueue.push(() => {
      try { resolve(task()); } catch (err) { reject(err); }
    });
    if (!mainScheduled) {
      mainScheduled = true;
      const flush = (): void => {
        mainScheduled = false;
        let ran = 0;
        while (ran < MAX_MAIN_BAKES_PER_FRAME && mainQueue.length > 0) {
          ran += 1;
          mainQueue.shift()?.();
        }
        if (mainQueue.length > 0) {
          mainScheduled = true;
          scheduleNext(flush);
        }
      };
      scheduleNext(flush);
    }
  });
}

export async function bakePlushPixelsInWorker(payload: PlushWorkerBakePayload): Promise<string | null> {
  const w = getWorker();
  if (!w) return null;
  const id = ++reqSeq;
  const bodyBuf = payload.bodyRgba.buffer.slice(payload.bodyRgba.byteOffset, payload.bodyRgba.byteOffset + payload.bodyRgba.byteLength);
  const glassesBuf = payload.glassesRgba ? payload.glassesRgba.buffer.slice(payload.glassesRgba.byteOffset, payload.glassesRgba.byteOffset + payload.glassesRgba.byteLength) : null;
  return new Promise<string | null>((resolve) => {
    pendingWorker.set(id, resolve);
    try {
      w.postMessage({ id, bodyBuf, glassesBuf, size: payload.size, drawPx: payload.drawPx, eyes: payload.eyes, eyeStyle: payload.eyeStyle }, glassesBuf ? [bodyBuf, glassesBuf] : [bodyBuf]);
    } catch {
      pendingWorker.delete(id);
      resolve(null);
    }
  });
}

export function disposePlushBakeWorker(): void {
  workerInst?.terminate();
  workerInst = null;
  revokeWorkerBlobUrl();
  workerFailed = false;
  for (const resolve of pendingWorker.values()) resolve(null);
  pendingWorker.clear();
  mainQueue.length = 0;
  mainScheduled = false;
}
