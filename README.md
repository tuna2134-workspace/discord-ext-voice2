# discord-ext-voice

Pybind11 + FFmpeg (`libavformat`/`libavcodec`/`libavutil`/`libswresample`) + Boost (Asio / Beast) + OpenSSL (`libssl`/`libcrypto`) + libsodium + libopus + `libdave` (Discord DAVE E2EE) で構築された、`discord.py` (`discord.VoiceProtocol`) 向けの C++ 音声再生・録音ライブラリです。

## 主な特徴

- **完全 C++ ネイティブ Voice Gateway v8 + WebSocket (Boost.Beast + Boost.JSON + OpenSSL `libssl`)**:
  - `aiohttp` や Python 側ゲートウェイ実装を一切持たず、C++ 側で TLS (SNI・証明書検証) / WebSocket・Heartbeat・JSON/Binary ディスパッチ・UDP IP Discovery 連携・DAVE MLS 遷移（Op 21–31）までを完結
- **Discord DAVE (E2EE) 対応**: Discord 公式 C++ ライブラリ `libdave` を統合し、MLS ハンドシェイクおよび音声フレームの E2EE 暗号化・復号に対応。
- **ネイティブ UDP トランスポート (Boost.Asio + libsodium)**:
  - Discord 74-byte IP Discovery
  - `aead_xchacha20_poly1305_rtpsize` / `aead_aes256_gcm_rtpsize` の AEAD 暗号化・復号（RTP 拡張ヘッダ・パディング・RTCP フィルタリング対応）
  - 20ms ドリフト補正付き専用再生スレッドと非同期 UDP 受信ループ
- **高速音声デコード・再生 (FFmpeg + libopus)**:
  - ローカルファイル / URL (`FileSource`, `URLSource`) / 生 48kHz Stereo S16LE PCM ストリーム (`PCMSource`)
  - リアルタイム音量調整、シーク、一時停止・再開、終了時 5 フレーム無音送信
- **マルチモード録音 (libopus + WAV / コールバック)**:
  - ユーザー別 WAV 出力 (`PerUserWaveSink`)
  - ミックス WAV 出力 (`MixedWaveSink`)
  - リアルタイム PCM コールバック (`CallbackSink`)
  - 同時併用 (`CompositeSink`)

## ビルド方法

```bash
# 依存パッケージ（Arch Linux の例）
sudo pacman -S --needed ffmpeg boost libsodium opus cmake ninja

# Python 仮想環境とビルド
uv venv .venv
uv pip install --python .venv/bin/python pybind11 scikit-build-core discord.py aiohttp pytest pytest-asyncio
cmake -S . -B build -G Ninja \
  -DPython_EXECUTABLE="$(pwd)/.venv/bin/python" \
  -Dpybind11_DIR="$(.venv/bin/python -m pybind11 --cmakedir)"
cmake --build build
cp build/_native*.so discord_ext_voice/
cp third_party/libdave/lib/libdave.so discord_ext_voice/
```

## 使い方

```python
import discord
from discord_ext_voice import NativeVoiceClient, PerUserWaveSink, MixedWaveSink

vc = await voice_channel.connect(cls=NativeVoiceClient)

# 再生
vc.play_file("music.mp3", volume=0.8)

# 録音（ユーザー別 WAV）
vc.start_recording(PerUserWaveSink("./recordings"))
# ...
files = vc.stop_recording()

await vc.disconnect()
```

完全な Bot サンプルは `examples/basic_bot.py` を参照してください。

## テスト実行

```bash
.venv/bin/pytest -v
```
