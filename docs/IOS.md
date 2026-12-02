# iOS 포팅 (iPhone / iPad)

슈퍼 마리오 오디세이 1.0.0을 iPhone에서 네이티브로 실행해요. [Deez-coder/SMO-android-port](https://github.com/Deez-coder/SMO-android-port)
(smo-recomp 기반 안드로이드 포트, GPL-3.0)의 리컴파일 코드와 런타임을 그대로 쓰고, Vulkan 렌더러는 MoltenVK를 거쳐
Metal로 돌아가요. 서명하지 않은 `SMO.ipa`를 만들기 때문에 **LiveContainer**로 바로 설치할 수 있어요.

> 실험 단계예요. 아직 실제 기기에서 확인하지 않았어요. 첫 빌드는 `check` 모드부터 돌려요.

> 이 저장소에는 **게임 데이터, 게임 코드, 키가 없어요.** 본인 스위치에서 직접 덤프한 게임과 키가 필요해요.

## 안드로이드판과 다른 점: 게임 코드는 빌드할 때 들어가요

iOS 앱은 자기가 가져오지 않은 코드를 실행할 수 없어요. 그래서 게임 코드를 C로 바꾸고 컴파일하는 일(lift)을
**빌드하는 Mac 또는 GitHub의 macOS 서버**에서 해요. 만든 앱에는 본인 게임에서 나온 코드가 들어 있어요.
**공개된 곳에 올리면 안 돼요.** 게임의 나머지 파일(RomFS: 그래픽, 소리, 영상)은 앱에 넣지 않고 폰에 따로 넣어요.

## 준비물

- **슈퍼 마리오 오디세이 1.0.0 기본판**: NSP 또는 XCI 하나(타이틀 ID `0100000000010000`). 업데이트는 적용하지 않은 것.
- 본인 스위치의 **`prod.keys`**
- PC(Windows / macOS / Linux)와 Python 3.11 이상: 게임에서 파일을 한 번 뽑을 때만 써요.
- 권장: 본인 스위치의 펌웨어(시스템 글꼴). 없으면 iOS의 글꼴로 대신하는데, 콘솔 전용 기호는 빠지고, iOS 글꼴을 못 찾으면 게임이
  시작하지 못해요(로그의 `nn::pl: ... NOT FOUND`).

## 1. PC에서 게임 파일 뽑기 (한 번만)

```bash
git clone https://github.com/ajellia81-cmd/SMO-iOS && cd SMO-iOS
python3 -m pip install pycryptodome lz4 zstandard capstone Pillow
python3 scripts/setup.py --dump <NSP가 있는 폴더> --keys <prod.keys> --only extract   # build/dump
python3 scripts/setup.py --dump <NSP가 있는 폴더> --keys <prod.keys> --only romfs     # build/romfs (약 5.1GB)
# 권장: 시스템 글꼴
python3 tools/extract/fw_fonts.py --fw <펌웨어 .nca 폴더> --keys <prod.keys>          # build/sysdata/fonts
```

`build/dump` 폴더를 **`dump.zip`** 으로 묶어요(zip 안에 `version.json`과 `base/`가 들어 있으면 돼요). 키와 NSP는 들어가지
않아요.

## 2. GitHub에서 빌드 (Mac 없이)

이 저장소의 Actions가 GitHub의 macOS 서버에서 `tools/ios/build_ios.py`로 .ipa를 만들어요(`.github/workflows/ios.yml`).
이 저장소에는 소스 코드만 있어서 공개해도 돼요. 게임에서 나온 것은 전부 **비공개 저장소 `SMO-iOS-private`** 에만 둬요.

1. **비공개 저장소에 덤프 올리기 (한 번만)**: `SMO-iOS-private`의 Releases에서 태그 **`dump`** 로 릴리스를 만들고
   `dump.zip`을 첨부해요. 앱 아이콘을 바꾸고 싶으면 같은 릴리스에 `icon.png`(정사각형)를 함께 올려요.
2. **토큰 (한 번만)**: GitHub 설정 > Developer settings > Fine-grained tokens에서 `SMO-iOS-private` 저장소에만,
   **Contents: Read and write** 권한으로 토큰을 만들어요. `SMO-iOS` 저장소의 Settings > Secrets and variables > Actions에
   **`PRIVATE_REPO_TOKEN`** 이름으로 넣어요.
3. **빌드**: `SMO-iOS`의 Actions > **iOS build** > Run workflow에서 **`ipa`** 를 골라요. 첫 빌드는 게임 코드를 lift하고
   컴파일하느라 오래 걸려요(한 시간 이상). 결과는 비공개 저장소 릴리스 `cache`에 저장돼서 다음 빌드부터는 빨라요.
4. **받기**: 비공개 저장소의 릴리스 **`latest`** 에 `SMO.ipa`가 올라와요(빌드할 때마다 바뀌어요).

`check`를 고르면(그리고 push할 때마다) 게임 파일 없이 런타임과 iOS 코드가 iOS용으로 컴파일되는지만 확인해요.

Mac이 있으면 직접 빌드해도 돼요: Xcode(한 번 실행), `brew install cmake ninja python`, 그다음
`python3 tools/ios/build_ios.py` (`build/dump`가 있어야 해요). 결과는 `build/ios/SMO.ipa`예요.

## 3. 설치와 게임 파일 넣기

1. `SMO.ipa`를 AirDrop이나 파일 앱으로 폰에 옮기고, LiveContainer에서 **+** 를 눌러 추가해요.
2. 한 번 실행하면 게임 파일이 없다는 안내가 떠요. 파일 앱에서 이 앱의 폴더(LiveContainer 안의 앱 데이터 폴더의
   `Documents`)에 다음처럼 넣어요:

```
Documents/
  dump/base/elf/main.elf
  dump/base/elf/sdk.elf
  dump/base/exefs/main.npdm
  romfs/                      (build/romfs 전체)
  sysdata/fonts/              (권장: build/sysdata/fonts)
```

3. 앱으로 돌아오면 1초 안에 파일을 확인하고 게임이 시작돼요. 첫 실행은 셰이더를 준비하느라 몇 분 걸려요.

저장 데이터와 설정은 `Documents/userdata`, `Documents/config`에, 로그는 `Documents/log.txt`(직전 실행은
`log.prev.txt`)에 남아요. 통합 로그(Console.app, `smo:`)에도 남아요.

## 화면

- **화면에 꽉 차요.** 처음 실행하면 화면비가 폰 화면 그대로예요(widescreen). 아이폰 18 프로맥스(2868×1320, 약 2.17:1)에서는
  3D가 가로 전체를 채우고 옆으로 더 보여요(Hor+).
- **해상도는 화면 픽셀과 1:1이에요.** 출력은 2868×1320 그대로, 3D도 처음 실행할 때 화면 높이(1320줄)로 그려요
  (`graphics.ini`의 `resolution_scale = screen`). 무거우면 Recomp 메뉴 > Resolution에서 낮춰요.
- 가로 모드 고정, 상태바 없음, 홈 인디케이터는 흐리게(두 번 쓸어 올리면 나가요), 화면이 꺼지지 않아요.
- **60Hz예요.** 앱이 ProMotion 120Hz를 요청하지 않아서(Info.plist에 `CADisableMinimumFrameDurationOnPhone` 없음) 60fps의
  각 프레임이 정확히 화면 갱신 1번 동안 보여요. LiveContainer 안에서는 호스트 앱의 Info.plist가 적용돼서 120Hz가 될 수 있어,
  화면에 정확히 60Hz를 요청하는 display link도 둬요(오르타에서 120Hz일 때 프레임이 1번/3번 갱신으로 번갈아 보이며 떨렸어요). 화면 갱신 신호에 맞춰 내보내요(`vsync = on`, FIFO).
  30fps(FPS limit 30 + Steady game speed)는 갱신 2번마다 그려요.
- 터치 버튼은 화면의 안전 영역 안(Dynamic Island, 홈 인디케이터 밖)에 놓여요.

## 조작

- **터치**: 안드로이드판과 같아요(떠 있는 스틱, 카메라 스틱, A B X Y, L ZL R ZR, - +, 십자키, SHAKE, 위 가운데 켜기/끄기 링).
  패드를 쓰면 숨고, 화면을 만지면 다시 나와요.
- **게임패드**: Backbone, DualSense, Xbox 등 iOS가 아는 패드. 첫 패드는 터치와 함께 1P예요.
  버튼은 위치 기준(오른쪽 버튼 = A)이고 `controls.ini`의 `layout = labels`로 글자 기준으로 바꿀 수 있어요.
- **진동**: 게임의 진동이 패드의 두 모터로 가요. iOS SDL3의 MFi 진동 코드를 DOAXBV 포트의 것으로 바꿔서
  (`tools/ios/sdl/mfi_rumble.m`) 패드를 열 때와 앱에 돌아올 때 햅틱 엔진을 미리 준비해요: **첫 진동에 끊기지 않고**,
  백그라운드 뒤에도 진동이 살아 있고, iOS가 30초 뒤 끊는 진동은 다시 시작해요. 햅틱 작업은 게임 스레드가 아닌 전용
  큐에서 해요.
- **폰 모션 센서**: 콘솔을 손에 든 것처럼 모션 조작(모자 던지기 등)에 쓰여요. `controls.ini`의 `motion = off`로 꺼요.

## Recomp 메뉴

안드로이드판의 인게임 메뉴(설정을 바꾸면 게임을 멈춘 채로 바로 보여 주는 오른쪽 패널)를 iOS로 옮겼어요.

- **패드의 가이드(홈) 버튼**으로 열고 닫아요. 가이드 버튼을 짧게 누를 때와 길게 누를 때 iOS가 하는 일(Backbone 앱 등)은
  iOS가 판단하는 그대로 두고, iOS가 앱에 넘겨 준 입력에만 메뉴를 열어요.
- 터치로는 화면 위 왼쪽의 **EX** 버튼으로 열어요.
- 패드 조작: 위/아래 항목, 좌/우 값 바꾸기, A(아래쪽 버튼) 선택, B(오른쪽 버튼)나 START 닫기.
- Restart와 Exit는 두 번 눌러야 해요. iOS 앱은 스스로 다시 시작할 수 없어서 **Restart는 저장이 끝난 뒤 앱을 닫아요.**
  앱을 다시 열면 돼요.

## 백그라운드

- 앱이 비활성(제어 센터, 앱 전환기)이나 백그라운드가 되면 게임을 멈추고, GPU 작업이 끝나기를 기다린 뒤 그리기를 멈춰요.
  iOS는 백그라운드에서 GPU 작업을 하는 앱을 끝내요.
- 멈춘 동안에는 게임에 화면 갱신 신호를 보내지 않아요. 그래서 돌아왔을 때 **빨리감기처럼 튀지 않고** 멈춘 곳에서
  이어져요(게임은 지난 프레임 뒤로 센 갱신 횟수만큼 진행하는 구조라서, 신호를 계속 보내면 그만큼 한꺼번에 진행돼요).
- 소리도 멈추고, 돌아오면 소리 출력을 새로 열어요(iOS가 예전 출력을 소리 없이 돌려줄 때가 있어서요).
- 돌아오면 패드의 진동을 다시 준비해요.
- LiveContainer 안에서는 SDL이 이 소식을 받지 못해서 iOS 알림(UIApplication)을 직접 받아요.
- 발열 상태(thermal state) 변화와 메모리 경고는 로그에 남아요.

## 코드 구조

- `runtime/ios/`: iOS 전용 코드.
  - `ios_app.m`: 앱, SDL3 창(화면 픽셀 그대로), 게임 스레드(64MB 스택), 백그라운드, 소리(SDL 오디오 스트림), 모션 센서.
  - `nnpad_ios.c`: 터치 버튼(안드로이드판을 안전 영역에 맞춰 옮김), 게임패드(SDL3), 진동.
  - `ios_menu.m`: Recomp 메뉴(UIKit).
  - `ndkmedia_avf.m`, `compat/media/`: 안드로이드판의 영상 플레이어(`android/android_movie.c`)가 쓰는 NDK 미디어 함수를
    AVFoundation으로 구현해서, 그 파일을 그대로 iOS에서 빌드해요.
  - `compat/malloc.h`: Darwin에 없는 `<malloc.h>`.
- 런타임의 iOS 분기는 `SMO_IOS`예요. 안드로이드판의 모바일용 동작(`__ANDROID__`)은 iOS에서도 쓰고, 안드로이드 전용 API만
  나눴어요. Linux 전용 호출(`/proc`, memfd, affinity, `clock_nanosleep` 등)은 `plat.h` / `plat_posix.c`에서 Darwin으로 바꿔요
  (공유 메모리는 Mach memory entry).
- `tools/target.py`: `SMO_LAYOUT=ios` — 게스트 주소는 0x78_0000_0000부터예요. 실기기(아이폰 18 프로맥스, LiveContainer)의 주소 공간은
  0x80_0000_0000까지인데, 0x10_0000_0000 ~ 0x70_0000_0000은 iOS가 통째로 잡아 두고 있어서 비어 있는 곳은 그 위 64GB뿐이었어요.
  빌드 입력 `ios_base`(SMO_IOS_BASE)로 옮길 수 있어요.
- `tools/ios/build_ios.py`: 빌드 전체. `wraps.py`: Apple 링커에 `--wrap`이 없어서 lift된 C에서 이름을 바꿔 같은 일을 해요.
  `patch_sdl_ios.py` + `sdl/mfi_rumble.m`: SDL3의 iOS 패치(DOAXBV iOS 포트에서 가져옴).
- `packaging/ios/`: `Info.plist`, 권한(`increased-memory-limit`, `extended-virtual-addressing`), 아이콘.
- 앱 이름은 안드로이드판과 같은 **Odyssey**, 아이콘도 안드로이드판의 것(`tools/android/make_icon.py`의 직접 그린 그림:
  밤하늘, 고리 있는 행성, 별)이에요. `tools/ios/make_icon.py`가 정사각형 iOS 아이콘으로 만들어요.

## 아직 확인할 것

- 실제 기기 확인 전이에요. iOS용 컴파일은 `check` 모드로 CI에서 확인해요.
- 게스트 주소와 메모리: 자리가 막히면 로그의 `plat: no memory at ...` 아래에 빈 구간(`free ...`)이 나와요.
- 2868×1320 렌더링의 성능: 무거우면 Resolution을 낮추거나 Frame generation을 써요.

## 한국어 (선택)

게임 1.0.0의 코드에는 한국어가 이미 들어 있지만(언어 목록의 KRko), 한국어 파일은 1.1.0 업데이트에서 추가됐습니다.
본인의 업데이트 NSP(1.1.0 이상, 이름에 `[0100000000010800]`)에서 한국어 파일만 꺼내 모드로 넣습니다. 게임의 나머지는 1.0.0 그대로입니다.

1. PC에서 업데이트 RomFS 추출: `python tools/extract/romfs.py --dir <NSP 폴더> --keys <prod.keys> --update`
2. 한국어 모드 만들기: `python tools/ios/korean_pack.py` → `build/SMO-korean.zip`
3. 아이폰 파일 앱에서 zip을 Odyssey 폴더에 풀기 (`Odyssey/mods/korean/romfs/LocalizedData/KRko`가 생기면 됨)
4. 아이폰 언어가 한국어면 자동으로 한국어, 아니면 `config/env.txt`에 `SMO_LANGUAGE=ko`

zip은 게임 데이터라 PC와 아이폰에만 두고 어디에도 올리지 마세요.
