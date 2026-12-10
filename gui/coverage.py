"""Fingertip coverage map: stitches enrolment touches together.

Each touch is matched (SIFT + ratio test, like the driver's sigfm matcher) to
touches already on the map; a rotation+translation is estimated with RANSAC
and the touch is drawn in place. Touches that overlap nothing yet are kept
and retried whenever the map grows.

Positions are relative (the first touch is the centre): the map shows how
much of the finger has been seen and where the gaps are, not where on the
real finger the sensor was.
"""
import math

import cv2
import numpy as np

CANVAS_W, CANVAS_H = 460, 560     # image pixels (~10 x 13 mm of finger)
RATIO = 0.75
MIN_INLIERS = 6


class CoverageMap:
    def __init__(self):
        self.sift = cv2.SIFT_create()
        self.matcher = cv2.BFMatcher()
        self.touches = []     # (keypoints, descriptors, image)
        self.edges = {}       # i -> {j: (transform i->j, inliers)}
        self.on_map = set()
        self.mask = np.zeros((CANVAS_H, CANVAS_W), np.uint8)
        self.mosaic = np.zeros((CANVAS_H, CANVAS_W), np.float32)
        self.weight = np.zeros((CANVAS_H, CANVAS_W), np.float32)
        # finger pad outline
        self.outline = np.zeros((CANVAS_H, CANVAS_W), np.uint8)
        cv2.ellipse(self.outline, (CANVAS_W // 2, CANVAS_H // 2),
                    (CANVAS_W // 2 - 10, CANVAS_H // 2 - 10), 0, 0, 360, 255, -1)

    # -------------------------------------------------------------- core
    def _relative(self, kp1, d1, kp2, d2):
        """Transform mapping image 1 coords into image 2 coords, or None."""
        if d1 is None or d2 is None or len(kp1) < 2 or len(kp2) < 2:
            return None, 0
        good = []
        for pair in self.matcher.knnMatch(d1, d2, k=2):
            if len(pair) == 2 and pair[0].distance < RATIO * pair[1].distance:
                good.append(pair[0])
        if len(good) < MIN_INLIERS:
            return None, 0
        src = np.float32([kp1[m.queryIdx].pt for m in good])
        dst = np.float32([kp2[m.trainIdx].pt for m in good])
        m, inl = cv2.estimateAffinePartial2D(src, dst, method=cv2.RANSAC,
                                             ransacReprojThreshold=4.0)
        if m is None or inl is None or int(inl.sum()) < MIN_INLIERS:
            return None, 0
        scale = math.hypot(m[0, 0], m[1, 0])
        if not 0.85 < scale < 1.15:  # same sensor: no real scaling allowed
            return None, 0
        return np.vstack([m, [0, 0, 1]]), int(inl.sum())

    def _draw(self, img, t):
        h, w = img.shape
        warp = t[:2]
        ones = np.ones((h, w), np.uint8) * 255
        m = cv2.warpAffine(ones, warp, (CANVAS_W, CANVAS_H), flags=cv2.INTER_NEAREST)
        g = cv2.warpAffine(img.astype(np.float32), warp, (CANVAS_W, CANVAS_H))
        sel = m > 0
        self.mask[sel] = 255
        self.mosaic[sel] += g[sel]
        self.weight[sel] += 1

    def add(self, img):
        """Add an 8-bit grayscale touch image. Returns True if it is on the map."""
        kp, des = self.sift.detectAndCompute(img, None)
        idx = len(self.touches)
        self.touches.append((kp, des, img))
        self.edges[idx] = {}
        for j in range(idx):
            rel, n = self._relative(kp, des, self.touches[j][0], self.touches[j][1])
            if rel is not None:
                self.edges[idx][j] = (rel, n)                    # idx -> j
                self.edges[j][idx] = (np.linalg.inv(rel), n)     # j -> idx
        self._rebuild()
        return idx in self.on_map

    def _rebuild(self):
        # largest connected group of touches
        seen, best = set(), []
        for start in range(len(self.touches)):
            if start in seen:
                continue
            comp, stack = [], [start]
            seen.add(start)
            while stack:
                a = stack.pop()
                comp.append(a)
                for b in self.edges[a]:
                    if b not in seen:
                        seen.add(b)
                        stack.append(b)
            if len(comp) > len(best):
                best = comp
        # root = best connected touch, centred; place others breadth-first
        root = max(best, key=lambda a: (len(self.edges[a]), -a))
        h, w = self.touches[root][2].shape
        pos = {root: np.array([[1, 0, (CANVAS_W - w) / 2], [0, 1, (CANVAS_H - h) / 2],
                               [0, 0, 1]], np.float64)}
        queue = [root]
        while queue:
            a = queue.pop(0)
            # strongest links first
            for b, (_, n) in sorted(self.edges[a].items(), key=lambda kv: -kv[1][1]):
                if b not in pos:
                    rel_b_to_a = self.edges[b][a][0]
                    pos[b] = pos[a] @ rel_b_to_a
                    queue.append(b)
        self.on_map = set(pos)
        self.mask[:] = 0
        self.mosaic[:] = 0
        self.weight[:] = 0
        for a, t in pos.items():
            self._draw(self.touches[a][2], t)

    # -------------------------------------------------------------- output
    def coverage(self):
        inside = self.outline > 0
        return float((self.mask[inside] > 0).sum()) / float(inside.sum())

    def counts(self):
        return len(self.on_map), len(self.touches) - len(self.on_map)

    def render(self):
        """BGR image: finger outline, covered area shows ridges, gaps grey."""
        out = np.full((CANVAS_H, CANVAS_W, 3), 40, np.uint8)
        out[self.outline > 0] = (70, 70, 70)
        if self.weight.max() > 0:
            ridge = np.zeros_like(self.mosaic)
            nz = self.weight > 0
            ridge[nz] = self.mosaic[nz] / self.weight[nz]
            g = np.clip(ridge, 0, 255).astype(np.uint8)
            tint = np.dstack([g * 0.55, g * 0.95, g * 0.55]).astype(np.uint8)
            out[nz] = tint[nz]
        contours, _ = cv2.findContours(self.outline, cv2.RETR_EXTERNAL, cv2.CHAIN_APPROX_NONE)
        cv2.drawContours(out, contours, -1, (200, 200, 200), 3)
        return out
