/*
 * Critically damped spring camera physics (zeta = 1) for ReplayFold Workbench.
 * Unconditionally stable at 60-144 Hz; snaps instantaneously under Reduced Motion.
 */

export function stepSpring(pos, vel, target, omega, dt) {
  const safeDt = Math.min(Math.max(dt, 0), 0.05);
  const e = pos - target;
  const exp = Math.exp(-omega * safeDt);
  const tmp = (vel + omega * e) * safeDt;
  return {
    pos: target + (e + tmp) * exp,
    vel: (vel - omega * tmp) * exp,
  };
}

export class SpringCamera {
  constructor(opts = {}) {
    this.panX = opts.panX ?? 0;
    this.panXVel = 0;
    this.targetPanX = this.panX;
    this.logZ = Math.log(Math.max(0.2, opts.zoom ?? 1));
    this.logZVel = 0;
    this.targetLogZ = this.logZ;
    this.panOmega = opts.panOmega ?? 14;
    this.zoomOmega = opts.zoomOmega ?? 24;
    this.minZoom = 0.2;
    this.maxZoom = 64;
    this.anchorScreenX = null;
    this.anchorWorldX = null;
    this.reducedMotion = Boolean(opts.reducedMotion);
  }

  get zoom() {
    return Math.exp(this.logZ);
  }

  setReducedMotion(flag) {
    this.reducedMotion = Boolean(flag);
    if (this.reducedMotion) {
      this.snap();
    }
  }

  snap() {
    this.panX = this.targetPanX;
    this.panXVel = 0;
    this.logZ = this.targetLogZ;
    this.logZVel = 0;
    this.anchorScreenX = null;
    this.anchorWorldX = null;
  }

  setImmediate(panX, zoom) {
    const z = Math.max(this.minZoom, Math.min(this.maxZoom, Number.isFinite(zoom) ? zoom : 1));
    this.panX = Number.isFinite(panX) ? panX : 0;
    this.targetPanX = this.panX;
    this.panXVel = 0;
    this.logZ = Math.log(z);
    this.targetLogZ = this.logZ;
    this.logZVel = 0;
    this.anchorScreenX = null;
    this.anchorWorldX = null;
  }

  jumpTo(targetPanX, targetZoom, omega = 12) {
    const z = Math.max(this.minZoom, Math.min(this.maxZoom, Number.isFinite(targetZoom) ? targetZoom : this.zoom));
    this.anchorScreenX = null;
    this.anchorWorldX = null;
    this.panOmega = omega;
    this.targetPanX = Number.isFinite(targetPanX) ? targetPanX : this.panX;
    this.targetLogZ = Math.log(z);
    if (this.reducedMotion) {
      this.snap();
    }
  }

  applyWheelZoom(deltaY, cursorScreenX, leftPad = 120) {
    const curZ = this.zoom;
    const cx = cursorScreenX - leftPad;
    if (this.anchorScreenX === null) {
      this.anchorScreenX = cx;
      this.anchorWorldX = (cx + this.panX) / curZ;
    }
    const minLog = Math.log(this.minZoom);
    const maxLog = Math.log(this.maxZoom);
    this.targetLogZ = Math.max(minLog, Math.min(maxLog, this.targetLogZ - deltaY * 0.0018));
    if (this.reducedMotion) {
      this.logZ = this.targetLogZ;
      this.logZVel = 0;
      const newZ = Math.exp(this.logZ);
      this.panX = this.anchorWorldX * newZ - this.anchorScreenX;
      this.targetPanX = this.panX;
      this.panXVel = 0;
      this.anchorScreenX = null;
      this.anchorWorldX = null;
    }
  }

  applyFling(velPxPerSec, minPan, maxPan) {
    if (this.reducedMotion) {
      this.panXVel = 0;
      return;
    }
    this.anchorScreenX = null;
    this.anchorWorldX = null;
    this.panOmega = 16;
    this.panXVel = Math.max(-2400, Math.min(2400, velPxPerSec));
    this.targetPanX = Math.max(minPan, Math.min(maxPan, this.panX + this.panXVel * 0.16));
  }

  step(dt, clampFn) {
    if (this.reducedMotion) {
      this.snap();
      return false;
    }
    let active = false;
    const sz = stepSpring(this.logZ, this.logZVel, this.targetLogZ, this.zoomOmega, dt);
    this.logZ = sz.pos;
    this.logZVel = sz.vel;
    if (Math.abs(this.logZ - this.targetLogZ) < 0.001 && Math.abs(this.logZVel) < 0.01) {
      this.logZ = this.targetLogZ;
      this.logZVel = 0;
    } else {
      active = true;
    }

    if (this.anchorScreenX !== null && this.anchorWorldX !== null) {
      const zNow = Math.exp(this.logZ);
      this.panX = this.anchorWorldX * zNow - this.anchorScreenX;
      this.targetPanX = this.panX;
      this.panXVel = 0;
      if (!active) {
        this.anchorScreenX = null;
        this.anchorWorldX = null;
      }
    } else {
      const sp = stepSpring(this.panX, this.panXVel, this.targetPanX, this.panOmega, dt);
      this.panX = sp.pos;
      this.panXVel = sp.vel;
      if (Math.abs(this.panX - this.targetPanX) < 0.25 && Math.abs(this.panXVel) < 2) {
        this.panX = this.targetPanX;
        this.panXVel = 0;
      } else {
        active = true;
      }
    }
    if (clampFn) {
      const clamped = clampFn(this.panX, Math.exp(this.logZ));
      this.panX = clamped.panX;
      this.logZ = Math.log(clamped.zoom);
    }
    return active;
  }
}
