# AE5Mirror · 手机投屏发送端（安卓）

配套 AE5Studio 模拟器的手机端投屏 APP：把手机屏幕（或 CarLife 车机端画面）编码成 H.264，
按极核 ZYNPG / ZEENO 的 10930 投屏协议发给模拟器（或实车仪表）。

## 连接方式

1. 手机与运行模拟器的电脑连同一个 Wi-Fi；
2. 打开模拟器日志里提示的地址（形如 `ZEENO 填 192.168.x.x:10930`）；
3. 在本 APP 里填该 IP（端口默认 10930），授权屏幕采集后点「开始投屏」；
4. 模拟器会自动切到固件投屏界面显示手机画面；断开后回到固件画面。

iPhone 上的 ZEENO 也可以用「局域网投屏模拟器」填同一个 `电脑IP:10930`。

## 功能

- **ZYNPG / ZEENO 投屏**：`MirrorEngine` / `MirrorService` 采集屏幕 → 原生分辨率采集 + GPU 等比缩放到
  1024×488 有效画布（放在 1024×600 码流 y=56..543 区域，与固件视频层 1:1）→ H.264 发送。
- **CarLife 车机互联模式**：`CarLifeHost` / `CarLifeLink` 作为 CarLife 车机端（HU）连接本机
  CarWith / Car+ / Jovi / CarLife+ 的 7 个回环端口，完成 CarLife 2.0 握手与 AES 加密后接收 H.264，
  复用 ZYNPG 投屏通道送到模拟器视频层。
- **CarLife 本机预览**：`CarLifePreviewView` + `CarLifeH264Decoder` 在 APP 内预览 CarLife 画面，
  点按 / 滑动 / 拖动按实际绘制区域反算 CarLife 画布坐标，经 CarLife TOUCH 通道（9340）回传给手机车联端。
- **画面调节**：缩放 60%–200%、水平/垂直偏移、适应留黑边 / 铺满等比裁边、复位，参数随探针 JSON
  下发给接收端 ffmpeg 滤镜执行。
- **身份模拟**：`ZeehoIdentity` / `ZeehoProtocol` 提供探针约定了的 HUID 等字段。

## 构建

本目录只包含 Java 源码、`AndroidManifest.xml`、资源文件与构建脚本；**不含签名 keystore**
（仓库不提交签名密钥）。`build_apk.sh` 用 Android SDK 的 `aapt` / `javac` / `dx`（或 d8）/ `zipalign` / `apksigner`
手工打包，路径可用环境变量覆盖：

```bash
export ANDROID_SDK=/usr/lib/android-sdk
export ANDROID_JAR=$ANDROID_SDK/platforms/android-34/android.jar
export BT29=$ANDROID_SDK/build-tools/29.0.3          # aapt / dx
export BT34=/path/to/build-tools/34                   # zipalign / apksigner（v1+v2+v3）
export KEYSTORE=/path/to/your.keystore KS_PASS=yourpass KEY_ALIAS=youralias
bash build_apk.sh
```

> 不同签名证书的 APK 不能互相覆盖安装；换签名请先卸载旧版。

## 版本

对应 `AndroidManifest.xml`：`versionName 1.4.1`（versionCode 10），与 2026-12-23 安装包内的 AE5Mirror.apk 一致。