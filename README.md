# emela-vision

[Emela](https://github.com/emela-lang/emela) で動画と画像を扱うライブラリです。動画ファイル、カメラ、配信の読み書きは FFmpeg に、画像の処理は OpenCV に任せます。

カメラの映像をぼかして、RTSP のサーバーへ配信するプログラムは、次のようになります。

```emela
import Ffmpeg.{Camera, Ffmpeg, READ, SystemFfmpeg, WRITE, WriteSettings}
import Opencv
import Std.Process.{Process}

fn main() {
  with Process(), SystemFfmpeg {
    settings = WriteSettings(size: (1280, 720), ..WRITE)
    with (
      camera = Ffmpeg.Read(Camera("/dev/video0"), READ),
      out = Ffmpeg.Write("rtsp://localhost:8554/live", settings),
    ) {
      loop relay() {
        camera.next() match {
          None -> out.finish()
          Some(frame) -> {
            out.write(Opencv.gaussian_blur(frame.image, 5, 1.2), frame.time)
            relay()
          }
        }
      }
    }
  }
}
```

| Pome | 中身 | 要るもの | ターゲット |
|---|---|---|---|
| `image` | 画像の型 | なし | js、native、wasm |
| `ffmpeg` | 動画を読む、動画ファイルに書く、配信する | FFmpeg | native |
| `opencv` | 画像ファイル、色、大きさ、ぼかし、二値化、輪郭、射影変換、点の追跡 | OpenCV | native |

このプログラムを動かすには、映像を受けて配る RTSP のサーバーが要ります。[MediaMTX](https://github.com/bluenviron/mediamtx) を起動しておけば、`ffplay rtsp://localhost:8554/live` で見られます。

音声、GPU、画面への表示は扱いません。決めたことと、確かめたことは [SPEC.md](SPEC.md) にあります。

## 用意するもの

Emela 0.29.3、C と C++ のコンパイラ、pkg-config、FFmpeg と OpenCV の開発用のファイルが要ります。

Ubuntu では、次のとおりです。

```sh
sudo apt install gcc g++ pkg-config libavdevice-dev libavformat-dev libavcodec-dev libswscale-dev libavutil-dev libopencv-dev
```

macOS では、FFmpeg は Homebrew で入れ、OpenCV は要る部分だけをこのリポジトリの `.deps` に建てます（10 分ほど）。

```sh
brew install ffmpeg pkgconf cmake ninja
tools/build-opencv.sh
```

## 使う

まだ版を出していないので、このリポジトリを、自分の Pome の隣に clone しておきます。

```sh
git clone https://github.com/Nyanziba/emela-vision
```

1. `emela new hello` で Pome を作り、`hello/Pome.toml` に次を書き足します。`[replace]` は隣の clone を使うため、`[external]` は C を呼ぶ Pome を許すためのものです。使わない Pome の行は要りません。

   ```toml
   [dependencies]
   "github.com/Nyanziba/emela-vision/image" = "v0.1.0"
   "github.com/Nyanziba/emela-vision/ffmpeg" = "v0.1.0"
   "github.com/Nyanziba/emela-vision/opencv" = "v0.1.0"

   [replace]
   "github.com/Nyanziba/emela-vision/image" = { path = "../emela-vision/image" }
   "github.com/Nyanziba/emela-vision/ffmpeg" = { path = "../emela-vision/ffmpeg" }
   "github.com/Nyanziba/emela-vision/opencv" = { path = "../emela-vision/opencv" }

   [external]
   allow = ["github.com/Nyanziba/emela-vision/ffmpeg", "github.com/Nyanziba/emela-vision/opencv"]
   ```

2. `hello/src/main.emel` にプログラムを書きます。

3. C コンパイラに渡す旗を `flags.sh` に出させて、`native` で動かします。

   ```sh
   cd hello
   emela pome install
   export EMELA_CC_ARGS="$(../emela-vision/flags.sh ffmpeg opencv)"
   emela run --target native
   ```

   旗を渡し忘れると、`EMELA_CC_ARGS lacks the flags of …` というエラーになります。`--target native` を忘れると、`supports only native` というエラーになります。

   `flags.sh` には、使う Pome だけを並べます。`opencv` を初めて並べたときは、OpenCV との橋渡しを `~/.cache/emela-opencv` に建てるので、数秒かかります。

## 動画を読む

```emela
import Ffmpeg.{Ffmpeg, File, READ, SystemFfmpeg}
import Std.Console.{Console}
import Std.Process.{Process}

fn main() {
  with Process(), SystemFfmpeg, input = Ffmpeg.Read(File("in.mp4"), READ) {
    console <- Console
    console.print_line("#{input.info()}")
    loop each() {
      input.next() match {
        None -> ()
        Some(frame) -> {
          console.print_line("#{frame.time}: #{frame.image}")
          each()
        }
      }
    }
  }
}
```

`next` は、次の 1 枚を `Some` で、終わりを `None` で返します。`frame.time` は、最初の 1 枚からの時間（マイクロ秒の `Int64`）です。`info` は、幅 `width`、高さ `height`、1 秒の枚数 `rate`（分からなければ 0）、符号化の名前 `codec` を返します。

| 読むもの | 書き方 |
|---|---|
| 動画ファイル | `File("in.mp4")` |
| 配信など、URL で開くもの | `Url("rtsp://192.168.0.10/live")` |
| この機械のカメラ | `Camera("/dev/video0")`。macOS では `Camera("default")` か、名前 |
| FFmpeg の入力装置や形式 | `Device("lavfi", "testsrc2")` |

`testsrc2` は、カメラが無くても使えるテスト映像です。終わりが無く、待たずに次々と来ます。`testsrc2=size=640x480:rate=30:duration=5` と書くと 5 秒で終わり、うしろに `,realtime` を足すと、カメラと同じ速さで来ます。

読み方は、`READ` から変えるところだけを書きます。たとえば、`ReadSettings(pixels: Gray8, latest: True, ..READ)` です。

| 項目 | 意味 | `READ` では |
|---|---|---|
| `pixels` | 画素の種類。`Rgb8`、`Bgr8`、`Gray8` | `Rgb8` |
| `size` | この大きさに伸び縮みさせる。`Some((640, 360))` | 元のまま |
| `latest` | 最新の 1 枚を渡し、それより古いものは捨てる | 1 枚も捨てない |
| `options` | FFmpeg の option。`[("rtsp_transport", "tcp")]` | なし |

**カメラや配信の画像に時間のかかる処理をするときは、`latest: True` にします。** `latest` なしでは、処理が間に合わないとだんだん遅れていきます。カメラでは、そのうち画像が抜けます。`srt://` と、UDP で受ける `rtsp://` では、画像の一部が欠けることもあります。

`rtsp://` は、ふつう UDP で受けます。通信の途中でデータが落ちると、欠けた所を周りから埋めた画像が来ます。落としたくなければ、`options` に `("rtsp_transport", "tcp")` を入れます。

配信が開くまでに、1〜6 秒ほどかかります。FFmpeg が映像の種類を調べているからです。`rtmp://` と、1 秒の枚数が少ない配信で、長くなります。`options` に `("analyzeduration", "500000")` を入れると、調べる長さを 0.5 秒までにします。

HTTP で届く JPEG の映像や、TCP で届く生の H.264 には、時間が入っていません。このときの `frame.time` は、届いた時間です。`latest` なしで処理が間に合わないと、遅れて読んだ分だけ、あとの時間になります。TCP で届く JPEG は、開くのに数秒かかることがあります。`Device("mjpeg", "tcp://192.168.0.10:5000")` のように形式を書くと、すぐに開きます。

開けない、途中で読めなくなった、といった失敗は、`escape` で受け取れます。受け取らなければ、理由を表示してプログラムが終わります。

```emela
import Ffmpeg.{CannotOpen, Ffmpeg, File, READ, ReadFailed, SystemFfmpeg}
import Std.Console.{Console}
import Std.Process.{Process}

fn main() {
  with Process() {
    console <- Console
    {
      with SystemFfmpeg, input = Ffmpeg.Read(File("in.mp4"), READ) {
        console.print_line("#{input.next().is_some()}")
      }
    } escape {
      CannotOpen(target:, message:) -> console.print_error_line("#{target}: #{message}")
      ReadFailed(message:)          -> console.print_error_line(message)
    }
  }
}
```

## カメラを読む

カメラが撮る大きさと枚数は、`options` で選びます。`size` は、撮った画像を伸び縮みさせるだけです。

```emela
import Ffmpeg.{Camera, Ffmpeg, READ, ReadSettings, SystemFfmpeg}
import Std.Console.{Console}
import Std.Process.{Process}

fn main() {
  with Process(), SystemFfmpeg {
    settings = ReadSettings(
      latest: True,
      options: [("input_format", "mjpeg"), ("video_size", "1280x720"), ("framerate", "30")],
      ..READ,
    )
    with camera = Ffmpeg.Read(Camera("/dev/video0"), settings) {
      console <- Console
      console.print_line("#{camera.info()}")
    }
  }
}
```

`input_format` は Linux だけの option です。macOS では書きません。カメラが頼んだとおりにできないときは、`CannotOpen` になります。

| | Linux | macOS |
|---|---|---|
| カメラの名前 | `/dev/video0` | `default` か、`FaceTime HDカメラ`、`MacBook Proのカメラ` などの名前。名前の先頭だけや、番号でも選べる |
| 大きさと枚数を選ばないとき | たいてい、前に使ったプログラムが選んだ大きさ。枚数はドライバーが決める | 1280×720 で 30 枚。無ければ、いちばん近いもの |
| `latest` なしで間に合わないとき | 34 枚ほど遅れてから、画像が抜ける | 2 枚ほど遅れてから、画像が抜ける |
| カメラが抜けたとき | すぐに失敗にする | 5 秒ほどで失敗にする |
| つながったまま、画像が来ないとき | 失敗にせず、待ち続ける | 5 秒ほどで失敗にする。最初の 1 枚は 10 秒待つ |

**Linux**

- カメラの名前は `v4l2-ctl --list-devices` で、選べる大きさと枚数は `v4l2-ctl -d /dev/video0 --list-formats-ext` で分かります。`v4l2-ctl` は `sudo apt install v4l-utils` で入ります。
- 大きい画像で枚数が足りないときは、`("input_format", "mjpeg")` を付けます。USB カメラの多くは、JPEG にしないと 1280×720 で 30 枚を送れません。
- `/dev/video0` の番号は、つなぎ直すと変わることがあります。`/dev/v4l/by-id/` には、変わらない名前があります。
- 1 台のカメラに、番号が 2 つ付くことがあります。画像が出るのは、たいてい小さいほうです。
- ssh で使うときなどに `Permission denied` になったら、`sudo usermod -aG video $USER` を実行して、ログインし直します。

**macOS**

- 名前は、機種と言語で違います。無い名前を渡すと、今あるカメラの一覧がエラーに出ます。無い大きさを頼むと、選べる大きさと枚数が出ます。
- 番号は、ふたを閉じたり、仮想カメラを入れたりすると変わります。名前で選ぶほうが確かです。
- カメラを使ってよいかを、macOS が初めの 1 回だけ尋ねます。許すのはプログラムではなく、それを起動したアプリ（ターミナルなど）です。あとから変えるには、「システム設定」の「プライバシーとセキュリティ」で「カメラ」を開きます。
- MacBook のふたを閉じると、内蔵カメラの画像は来ません。
- 最初の 1、2 枚は、真っ黒なことがあります。
- USB カメラでは、1280×720 以上で 30 枚を選べないことがあります。FFmpeg が、カメラの送る JPEG ではなく、遅い生の画像を選ぶためです。
- 画像の来ないカメラを 8 回開くと、それからは開けなくなります。プログラムを起動し直します。

長く動かすプログラムでは、カメラが抜けたり止まったりすることに備えます。次のプログラムは、画像が 2 秒来ないか、失敗したら、カメラを閉じて開き直します。

```emela
import Ffmpeg.{Camera, CannotOpen, Ffmpeg, READ, ReadFailed, ReadSettings, SystemFfmpeg}
import Std.Clock.{Clock}
import Std.Console.{Console}
import Std.Process.{Process}
import Std.Task

fn main() {
  with Process(), SystemFfmpeg {
    console <- Console
    clock <- Clock
    loop open() {
      {
        with camera = Ffmpeg.Read(Camera("/dev/video0"), ReadSettings(latest: True, ..READ)) {
          loop each() {
            Task.timeout(2000, || camera.next()) match {
              Some(Some(frame)) -> {
                console.print_line("#{frame.time}: #{frame.image}")
                each()
              }
              _ -> console.print_error_line("no picture came")
            }
          }
        }
      } escape {
        CannotOpen(target:, message:) -> console.print_error_line("#{target}: #{message}")
        ReadFailed(message:)          -> console.print_error_line(message)
      }
      clock.sleep(1000)
      open()
    }
  }
}
```

録画や配信を続けるときは、`Ffmpeg.Write` を `loop open()` の外で開きます。中で開くと、開き直すたびに同じファイルを上書きします。`frame.time` は、カメラを開き直すと 0 に戻るので、開いた時刻を足します。

1. `Ffmpeg.Write` の前に `start = clock.now()` と書く。
2. `loop open()` の初めに `opened = clock.now().since(start).to_milliseconds() * 1000` と書く。
3. `out.write(frame.image, opened + frame.time)` で書く。

## 動画を書く

動画ファイルに書くときは、`Ffmpeg.Write` に書く先を渡します。大きさは必ず決めます。

```emela
import Ffmpeg.{Ffmpeg, File, READ, SystemFfmpeg, WRITE, WriteSettings}
import Std.Process.{Process}

fn main() {
  with Process(), SystemFfmpeg, input = Ffmpeg.Read(File("in.mp4"), READ) {
    settings = WriteSettings(size: (640, 360), rate: input.info().rate, ..WRITE)
    with output = Ffmpeg.Write("out.mkv", settings) {
      loop copy() {
        input.next() match {
          None -> output.finish()
          Some(frame) -> {
            output.write(frame.image, frame.time)
            copy()
          }
        }
      }
    }
  }
}
```

`write` は、画像と、それを見せ始める時間（マイクロ秒の `Int64`）を受け取ります。時間は、前の画像より大きくします。自分で時間を決めるなら、30 fps の `i` 枚目は `Int64.from_int(i) * 1000000 / 30` です。最後に `finish` を呼びます。

入れ物と符号化は、書く先から決まります。

| 書く先 | 入れ物 |
|---|---|
| `out.mkv`、`out.mp4` など | 名前の終わりで決まる |
| `rtsp://…` | RTSP |
| `rtmp://…` | FLV |
| `srt://…`、`udp://…`、`tcp://…` | MPEG-TS |
| `%04d.png` | 1 枚ずつの画像ファイル |

符号化は、入れ物が受け付ければ H.264 です（`.mpg`、`.vob`、`.mxf` は MPEG-1 か MPEG-2）。変えたいときは、`WRITE` から変えるところだけを書きます。

| 項目 | 意味 | `WRITE` では |
|---|---|---|
| `size` | 動画の幅と高さ。違う大きさの画像は、これに合わせて伸び縮みさせる | 必ず書く |
| `rate` | 1 秒のおよその枚数。`.mkv`、`.mp4`、配信では、画像を見せる時間は `write` に渡した時間で決まり、`rate` では変わらない | 30.0 |
| `format` | 入れ物。`Some("mpegts")` | 書く先から決める |
| `codec` | 符号化器。`Some("libx265")` | 入れ物から決める |
| `bit_rate` | 1 秒のビット数。`Some(4000000)` | 画質をそろえる |
| `options` | FFmpeg の option。`[("preset", "ultrafast")]` | なし |

### 気をつけること

- **カメラの録画は `.mkv` か `.ts` にします。** Ctrl-C などのシグナルで止めると、後始末が走りません。`.mkv` と `.ts` は最後の 60 枚ほど（30 fps で 2 秒）を除いて見られますが、`.mp4` は開けなくなります。
- 1 秒に 1 枚のような遅い録画では、60 枚が 1 分になります。`("tune", "zerolatency")` を付けると、止める 1 秒ほど前まで残ります。
- 同じ名前のファイルは上書きします。
- `finish` を呼ばずに閉じても、最後まで書きます。ただし、書けなかったことは分かりません。
- H.264 では、幅と高さを偶数にします。
- 配信は、遅れを小さくするために、画質より速さを取ります。1080p で 30 枚の配信は、4 コアの Core i5-1135G7 で間に合います。細かい雑音の多い映像では間に合わないことがあるので、`("preset", "ultrafast")` にするか、大きさを下げます。
- `srt://` の `finish` は、URL の `latency` より 1 秒長くかかります。すぐに閉じると、受ける側が抱えている最後の画像が消えるためです。受ける側だけで長い `latency` を決めているときは、送る側の URL にも同じ値を書きます。

## 画像を処理する

```emela
import Image.{Gray8, Rgb8}
import Opencv
import Opencv.{ImageFiles, SystemImageFiles}
import Std.Process.{Process}

fn main() {
  with Process(), SystemImageFiles {
    files <- ImageFiles
    photo = files.read("photo.jpg", Rgb8)
    smooth = Opencv.gaussian_blur(Opencv.convert(photo, Gray8), 5, 1.2)
    files.write("edges.png", Opencv.canny(smooth, 50.0, 150.0))
  }
}
```

どの関数も新しい画像を返し、渡した画像は変えません。大きさが偶数のぼかしのように、OpenCV が受け付けない引数は defect になり、理由が出ます。

| したいこと | 関数 |
|---|---|
| 画素の種類を変える | `convert(image, pixels)` |
| 大きさを変える | `resize(image, width, height, interpolation)`。縮めるなら `Area`、広げるなら `Linear` か `Cubic` |
| ぼかす | `gaussian_blur(image, size, sigma)`、`median_blur(image, size)`。`size` は奇数 |
| 二値にする | `threshold(image, level)`、`otsu(image)`（しきい値を求める）、`adaptive_threshold(image, average, size, offset)`。`average` は `Mean` か `Gaussian` |
| 輪郭を取り出す | `canny(image, low, high)` |
| 明るい所を太らせる、細らせる | `dilate(image, shape, size)`、`erode(image, shape, size)`。`shape` は `Rectangle`、`Ellipse`、`Cross` |
| 斜めに写ったものを正面から見る | `perspective(from:, to:)`、`corners(width, height)`、`apply(perspective, point)`、`warp(image, perspective, width, height, interpolation)` |
| 目印になる点を探し、次の画像で追う | `good_features(image, count, quality, distance)`、`track(before, after, points)` |
| ファイルの中身と画像を行き来する | `decode(file, pixels)`、`encode(image, format)`。`format` は `Png`、`Bmp`、`Jpeg(quality: 90)`、`Webp(quality: 90)` |
| 画像ファイルを読み書きする | effect `ImageFiles` の `read(path, pixels)`、`write(path, image)` |

`otsu`、`adaptive_threshold`、`good_features` には、`Gray8` の画像を渡します。

斜めに写ったページを正面から見た画像にするには、写真の中での 4 つの角を渡します。

```emela
import Image.{Image}
import Opencv
import Opencv.{Corners, Linear, Point}

fn straighten(photo: Image) -> Option[Image] {
  page = Corners(
    top_left: Point(102.0, 80.0),
    top_right: Point(530.0, 95.0),
    bottom_right: Point(560.0, 420.0),
    bottom_left: Point(70.0, 400.0),
  )
  Opencv.perspective(from: page, to: Opencv.corners(210, 297)).map(
    |p| Opencv.warp(photo, p, 210, 297, Linear),
  )
}
```

点を追うには、前の画像で `good_features` が見つけた点を、`track` で次の画像から探します。`track` は、渡した点と同じ順に、見つかれば `Some`、見つからなければ `None` を返します。

```emela
import Image.{Image}
import Opencv
import Opencv.{Point}

fn matches(before: Image, after: Image) -> List[(Point, Point)] {
  points = Opencv.good_features(before, 100, 0.01, 10.0)
  List.zip(points, Opencv.track(before, after, points)).filter_map(
    |(old, found)| found.map(|new| (old, new)),
  )
}
```

これは、多くて 100 個の点を、10 画素以上離して選びます。`0.01` は、いちばん目立つ点の 100 分の 1 より弱い点を捨てる、という意味です。

画素を 1 つずつ見るには、`image` の `image.at(x, y, channel)` を使います。画像の外なら `None` です。画像を自分で作るには、`Image.from_bytes(width, height, pixels, data)` に、行ごとに隙間なく並べたバイト列を渡します。長さが合わなければ `None` です。

関数と型の詳しい説明は、それぞれの Pome のフォルダで `emela doc` を打つと、`target/emela/doc/index.html` にできます。

## 知っておくこと

- **画素の値は、機械と FFmpeg の版で少し違います。** FFmpeg の色の変換が、CPU と版で違うためです。同じ機械の `ffmpeg` コマンドとは一致します。`Gray8` は、0 から 255 までの全範囲を使います。
- **本物のカメラで試したのは、MacBook の内蔵カメラだけです。** Linux のカメラは、ドライバーの代わりをするプログラムで確かめました。
- **社外に配るときは、FFmpeg のライセンスを確かめてください。** Homebrew と Ubuntu の FFmpeg は GPL で、それを組み込んだプログラムを配ると GPL の条件がかかります。H.264 の符号化に使う libx264 も GPL です。

## 試す

`EMELA` に Emela 0.29.3 の実行ファイルを入れておきます。`check` の試験には `ffmpeg` コマンドも要ります。

```sh
export EMELA=emela
(cd image && $EMELA test)
EMELA_CC_ARGS="$(./flags.sh ffmpeg)" $EMELA test --target native ffmpeg
EMELA_CC_ARGS="$(./flags.sh opencv)" $EMELA test --target native opencv
check/ffmpeg/build.sh && check/ffmpeg/run.sh && check/ffmpeg/edges.sh && check/ffmpeg/net.sh
check/ffmpeg/v4l2.sh                          # Linux だけ
check/opencv/build.sh && check/opencv/run.sh
check/relay/run.sh
```

手元のカメラで試すには、`check/ffmpeg/camera.sh default` のように、カメラの名前を渡します。同じカメラを `ffmpeg` コマンドでも読んで、向きと色を比べます。撮った画像は残しません。

## ライセンス

[Apache-2.0](LICENSE) です。FFmpeg と OpenCV は、このリポジトリに入っていません。それぞれのライセンスに従います。
