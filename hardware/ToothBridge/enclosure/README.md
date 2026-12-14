# ToothBridge enclosure STL models

This directory holds four STL files for printing. The files are binary STL. The front and back panels each come in a patterned and a plain version.

STL files do not record units. Imported as millimetres, the models measure:

| File | Version | Bounding box (mm) | Triangles |
|:---|:---|---:|---:|
| `front-face-patterned.STL` | Front panel, patterned | 28 × 10 × 60.5 | 1,486,882 |
| `front-face-plain.STL` | Front panel, plain | 28 × 10 × 60.5 | 1,407,522 |
| `back-face-patterned.STL` | Back panel, patterned | 28 × 9.4 × 44 | 142,572 |
| `back-face-plain.STL` | Back panel, plain | 28 × 9.4 × 44 | 28,650 |

The patterned versions have more triangles, so slicers take longer to load them.

## Renders

These images show three-quarter views of the models on a transparent background. The pattern sits on the outside face of each panel.

| Front panel, patterned | Front panel, plain |
|:---:|:---:|
| <img src="renders/front-face-patterned.png" width="460" alt="Front panel, patterned"> | <img src="renders/front-face-plain.png" width="460" alt="Front panel, plain"> |

| Back panel, patterned | Back panel, plain |
|:---:|:---:|
| <img src="renders/back-face-patterned.png" width="460" alt="Back panel, patterned"> | <img src="renders/back-face-plain.png" width="460" alt="Back panel, plain"> |

## Regenerating the renders

This directory holds no editable source files. The STL files are the source for the models and for the images in `renders/`. To rebuild the images:

```
python3 -m venv /tmp/enclosure-render \
  && /tmp/enclosure-render/bin/pip install -q -r tools/enclosure-render-requirements.txt
/tmp/enclosure-render/bin/python tools/render_stl.py hardware/ToothBridge/enclosure/*.STL \
    --outdir hardware/ToothBridge/enclosure/renders
```

The renderer draws offscreen through EGL, so it needs no display.

[中文说明](README_zh.md)
