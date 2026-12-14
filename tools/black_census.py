import sys, glob, os, cv2
d = sys.argv[1]
fs = sorted(glob.glob(os.path.join(d, 'd3d12_frame_*.bmp')))
r = []
for f in fs:
    g = cv2.imread(f, cv2.IMREAD_GRAYSCALE)
    h = g.shape[0]
    r.append(((g[: int(h * .7)] < 3).mean(), g[int(h * .8):].mean()))
single, sustained = [], []
for i in range(1, len(r) - 1):
    up, hud = r[i]
    if up > 0.85 and hud > 6:
        if r[i - 1][0] < 0.6 and r[i + 1][0] < 0.6:
            single.append(i)
        else:
            sustained.append(i)
print(f'{d}: frames={len(r)} singleBlack={len(single)} {single[:20]} otherBlack={len(sustained)}')
