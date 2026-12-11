# 应用图标

桌面端图标由 `web/src/assets/ToothBrush.svg` 生成。它同时是网页界面里的标志，全仓库只维护这一份。填充色用界面文字色 `#E7EDF4`（定义在 `web/src/styles/colors.ts`）。

在仓库根目录重新生成：

```
npx tauri icon web/src/assets/ToothBrush.svg
```

这条命令重写本目录下的全部图标，包括 iOS 与 Android 的。换标志时只改 `web/src/assets/ToothBrush.svg`，不要手改生成出来的文件。

图标在编译 Rust 代码时写进二进制，Cargo 不跟踪本目录。生成图标后要让应用重编译一次，例如运行 `touch src-tauri/src/lib.rs`，再启动 `tauri dev`。漏掉这步时，程序会继续用编译时嵌入的旧图标。
