"""Rasterize a SWF line as one painted outline, including its caps and joins."""
import math


def _pieces(points, style, radius):
    # Coordinates are already in texture space. Each convex part contributes
    # to the union, so two intersecting segments don't apply alpha twice.
    pts = [points[0]]
    for p in points[1:]:
        if math.dist(p, pts[-1]) > 1e-7:
            pts.append(p)
    if len(pts) < 2:
        return
    closed = not style.no_close and pts[0] == pts[-1]
    normals = []
    for i, ((x, y), (u, v)) in enumerate(zip(pts, pts[1:])):
        dx, dy = u-x, v-y
        m = radius / math.hypot(dx, dy)
        a, b = -dy*m, dx*m
        normals.append((a, b))
        if not closed:
            if i == 0 and style.start_cap == 2:
                x, y = x-b, y+a
            if i == len(pts)-2 and style.end_cap == 2:
                u, v = u+b, v-a
        yield [(x+a, y+b), (u+a, v+b), (u-a, v-b), (x-a, y-b)]

    def arc(x, y, angle, span):
        # Bound the sagitta even on a wide pen. Straight paths cost no arcs.
        n = min(96, max(2, math.ceil(abs(span)*math.sqrt(radius*2))))
        return [(x+radius*math.cos(angle+span*i/n), y+radius*math.sin(angle+span*i/n))
                for i in range(n+1)]

    if not closed:
        for (x, y), (a, b), cap, direction in (
                (pts[0], normals[0], style.start_cap, 1),
                (pts[-1], normals[-1], style.end_cap, -1)):
            if cap == 0:
                yield arc(x, y, math.atan2(b, a), direction*math.pi)
    for i in range(0 if closed else 1, len(pts)-1):
        x, y = pts[i]
        a, b = normals[i-1]
        c, d = normals[i]
        cross = a*d-b*c
        dot = a*c+b*d
        if abs(cross) < 1e-10 and dot > 0:
            continue
        if cross > 0:
            a, b, c, d = -a, -b, -c, -d
        if style.join == 0:
            yield [(x, y)] + arc(x, y, math.atan2(b, a), math.atan2(cross, dot))
        else:
            between = []
            if style.join == 2:
                denom = 1 + dot / (radius*radius)
                if denom > 1e-10 and 2 <= style.miter_limit**2 * denom:
                    between = [(x+(a+c)/denom, y+(b+d)/denom)]
            yield [(x, y), (x+a, y+b), *between, (x+c, y+d)]


def paint_stroke(buf, w, h, points, width, style, color, sampler):
    if len(points) < 2:
        return
    # A small active-edge table avoids allocating a supersampled texture.
    # Every polygon winds the same way, making nonzero winding a union.
    starts = {}
    first, last = h*4, 0
    for poly in _pieces(points, style, width*.5):
        if sum(x*v-y*u for (x, y), (u, v) in zip(poly, poly[1:]+poly[:1])) < 0:
            poly.reverse()
        for (x, y), (u, v) in zip(poly, poly[1:]+poly[:1]):
            lo = max(0, math.ceil(min(y, v)*4-.5))
            hi = min(h*4, math.ceil(max(y, v)*4-.5))
            if lo >= hi:
                continue
            first, last = min(first, lo), max(last, hi)
            slope = (u-x)/(v-y)
            starts.setdefault(lo, []).append((hi, x*4+(.5-y*4)*slope, slope, 1 if v>y else -1))
    active = []
    samples = {}
    for sy in range(first, last):
        if active:
            active = [e for e in active if sy < e[0]]
        active.extend(starts.get(sy, ()))
        winding = 0
        for xx, d in sorted((math.ceil(x+sy*m-.5), d) for _, x, m, d in active):
            if not winding:
                left = max(0, xx)
            winding += d
            if winding:
                continue
            right = min(w*4, xx)
            for x in range(left >> 2, (right+3) >> 2):
                n = min(right, x*4+4) - max(left, x*4)
                if n > 0:
                    samples[x] = samples.get(x, 0) + n
        if not samples or (sy % 4 != 3 and sy+1 < last):
            continue
        y = sy >> 2
        for x, count in samples.items():
            c = sampler(x, y) if sampler else color
            if not c:
                continue
            a = ((c >> 24)*count+8) >> 4
            if not a:
                continue
            j = (y*w+x)*4
            back = (buf[j+3]*(255-a)+127)//255
            if not back:
                buf[j], buf[j+1], buf[j+2] = (c >> 16) & 255, (c >> 8) & 255, c & 255
            else:
                for k, shift in enumerate((16, 8, 0)):
                    buf[j+k] = (((c >> shift) & 255)*a + buf[j+k]*back)//(a+back)
            buf[j+3] = a+back
        samples.clear()
