# ToothBridge 外壳 STL 模型

本目录存放四个打印用 STL 文件。文件为二进制 STL。前面板和后面板各有带纹理与普通版本。

STL 文件不记录单位。按毫米导入切片软件时，外形尺寸如下：

| 文件 | 版本 | 外形尺寸（mm） | 三角面数 |
|:---|:---|---:|---:|
| `front-face-patterned.STL` | 前面板，带纹理 | 28 × 10 × 60.5 | 1,486,882 |
| `front-face-plain.STL` | 前面板，普通 | 28 × 10 × 60.5 | 1,407,522 |
| `back-face-patterned.STL` | 后面板，带纹理 | 28 × 9.4 × 44 | 142,572 |
| `back-face-plain.STL` | 后面板，普通 | 28 × 9.4 × 44 | 28,650 |

带纹理版本的三角面数更高，切片软件加载时间更长。

## 渲染图

下列图片是模型的四分之三视角渲染，背景透明。纹理位于各面板外表面。

| 前面板，带纹理 | 前面板，普通 |
|:---:|:---:|
| <img src="renders/front-face-patterned.png" width="460" alt="前面板，带纹理"> | <img src="renders/front-face-plain.png" width="460" alt="前面板，普通"> |

| 后面板，带纹理 | 后面板，普通 |
|:---:|:---:|
| <img src="renders/back-face-patterned.png" width="460" alt="后面板，带纹理"> | <img src="renders/back-face-plain.png" width="460" alt="后面板，普通"> |

## 重新生成渲染图

本目录未包含可编辑源文件。STL 文件既是模型源文件，也是 `renders/` 里图片的来源。重新生成图片：

```
python3 -m venv /tmp/enclosure-render \
  && /tmp/enclosure-render/bin/pip install -q -r tools/enclosure-render-requirements.txt
/tmp/enclosure-render/bin/python tools/render_stl.py hardware/ToothBridge/enclosure/*.STL \
    --outdir hardware/ToothBridge/enclosure/renders
```

渲染通过 EGL 在离屏完成，不需要显示器。

[English](README.md)
