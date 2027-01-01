# 모니터 밝기 조정 (Bloom 애드온)

[English](README.md)

[Bloom](https://github.com/hyeon1035298/Bloom) 런처용 애드온으로, Windows 11 작업표시줄에서 모니터 밝기를 조절합니다. 작은 모니터 아이콘에 밝기가 나오고, 클릭하면 모니터별 슬라이더가 있는 창이 열립니다.

- 모니터마다 슬라이더. 외부 모니터는 DDC/CI, 노트북 내장 화면은 WMI로 바꿉니다
- PillTaskbar의 독립형 작업표시줄에서 아이콘 위 휠로 모든 모니터를 같은 만큼 조절
- 모니터별 범위 맞추기: 창의 0과 100이 가리킬 실제 밝기를 정해 밝기가 다른 모니터를 나란히 움직입니다
- 모두 함께: 슬라이더 하나를 움직이면 다른 모니터도 같은 값으로
- 단축키(처음에는 Ctrl+Alt+↑ / ↓), 설정에서 바꿀 수 있음
- 유휴 시 어둡게: 정한 시간 동안 입력이 없으면 정한 밝기로 낮추고 입력이 오면 되돌립니다. 동영상처럼 화면을 켜 두는 프로그램이 있으면 어둡게 하지 않습니다
- DDC/CI 대비와 모니터 하나 끄기, 마우스를 움직일 때까지 모든 화면을 끄는 버튼

[PillTaskbar](https://github.com/hyeon1035298/PillTaskbar_BloomAddon)의 독립형 작업표시줄에서는 아이콘이 시계 옆에 놓입니다. Windows 작업표시줄과 PillTaskbar 호환 모드에서는 시계 옆 알림 영역에 저절로 나옵니다. 숨겨진 아이콘 안으로 옮겨 두면 업데이트한 뒤에도 그대로 숨어 있습니다. PillTaskbar를 켜 두지 않아도 됩니다. 메모리 정리와 커피 애드온도 켜 두면 아이콘이 독립형 작업표시줄 시계 옆에 나란히 놓이고, 창은 한 번에 하나만 열립니다.

## 작동 방식

애드온은 별도 프로그램으로 실행되어 파일 탐색기에 코드를 넣지 않습니다. Bloom이 PillTaskbar의 작은 호스트 프로그램을 실행하면 호스트가 애드온을 켜고 계속 지켜봅니다.

프로그램은 아이콘을 보여 주고, 필요할 때만 창을 열며, 모니터를 맡는 작업 스레드 하나를 둡니다. DDC/CI와 WMI 호출은 모두 그 스레드에서 처리하고, 슬라이더를 움직이는 동안에는 모니터마다 마지막 값만 적용합니다. 그래서 느린 모니터 때문에 창이 멈추지 않습니다. 모니터 목록은 창을 열 때와 디스플레이가 바뀔 때 읽습니다.

## 필요한 것

- Windows 11, 64비트
- Bloom 2.0.0 이상
- 외부 모니터는 모니터 메뉴에서 DDC/CI가 켜져 있어야 합니다(대부분 처음부터 켜져 있음)

## 설치

1. [Releases](https://github.com/hyeon1035298/MonitorBrightness_BloomAddon/releases)에서 `MonitorBrightness_BloomAddon-<버전>.zip`을 받습니다.
2. `%LOCALAPPDATA%\Bloom\user-addons\brightness\`에 풉니다. 폴더 이름은 `brightness`여야 합니다.
3. Bloom을 다시 시작하고 설정 › 애드온에서 "모니터 밝기 조정"을 켭니다.

Bloom은 애드온을 시작하기 전에 모든 파일을 `addon.json`의 SHA-256과 대조합니다. 지우려면 애드온을 끄고 폴더를 지우면 됩니다.

## 쓰는 법

- **아이콘 위 휠**: PillTaskbar의 독립형 작업표시줄에서 보이는 모든 모니터 밝기를 한 단계(기본 5 %)씩 올리거나 내립니다.
- **아이콘 누르기**: 창이 열립니다. 슬라이더를 끌거나 누르고, 화살표 키로 움직이고, 그 위에서 휠을 굴리고(한 칸 1 %), 숫자를 눌러 직접 입력합니다. 모니터 이름 옆의 점 세 개 버튼을 누르면 그 모니터의 대비와 [이 모니터 끄기]가 나옵니다. 그렇게 끈 모니터는 모니터의 전원 버튼으로 켭니다.
- **창 위쪽**: [모두 함께], 모든 화면 끄기(마우스나 키를 움직이면 켜짐), 설정.
- **설정**: 작업표시줄 숫자(첫 모니터나 평균), 휠 한 칸, 모니터별 범위와 창에 보일지, 단축키(칸을 누르고 새 조합을 누름. Backspace는 지우기, Esc는 그대로), 한 번에 바뀌는 양, 유휴 시 어둡게.

DDC/CI가 꺼진 모니터는 창에 이름과 [다시 찾기] 버튼으로 알립니다. 다른 프로그램이 이미 쓰는 단축키는 그 칸에 적힙니다.

라이트와 다크는 Bloom의 설정을, 창의 모양은 Bloom의 테마(기본, 글래스)를, 창의 유리는 Bloom의 유리 효과를 따릅니다. 나머지 설정은 모드가 `%LOCALAPPDATA%\Bloom\addons\brightness\prefs.json`에 저장합니다.

## 소스에서 빌드

`x86_64-w64-mingw32`를 대상으로 하는 clang(llvm-mingw나 Windhawk에 딸린 컴파일러), Python 3, Git Bash 같은 bash 셸이 필요합니다. PillTaskbar의 애드온 도구로 빌드하므로 두 저장소를 나란히 받습니다.

```
git clone https://github.com/hyeon1035298/MonitorBrightness_BloomAddon
git clone https://github.com/hyeon1035298/PillTaskbar_BloomAddon
cd MonitorBrightness_BloomAddon
export CXX=/path/to/llvm-mingw/bin/clang++.exe   # 없으면 Windhawk의 컴파일러
bash build.sh
```

PillTaskbar_BloomAddon을 다른 곳에 받았다면 `PILL_ROOT`로 가리킵니다. llvm-mingw에는 C++/WinRT 헤더가 없으므로, 워크플로처럼 Windows SDK의 `cppwinrt.exe`가 만든 폴더를 `CPPWINRT_INCLUDE`로 지정합니다. 결과는 `build/addon`에 생깁니다.

`.github/workflows/build.yml`은 푸시마다 `PILL_REF`에 고정한 PillTaskbar_BloomAddon 커밋으로 빌드합니다. `v*` 태그는 zip, 그 SHA-256, 두 저장소의 커밋을 적은 `SOURCE.txt`를 릴리스로 올립니다.

## 라이선스

이 애드온은 GNU General Public License 버전 3(3 한정)의 자유 소프트웨어입니다. `LICENSE`를 보십시오.

런타임과 호스트에는 MinHook(BSD-2-Clause)과 Zydis(MIT)가 들어 있습니다. 출처와 라이선스 전문은 `THIRD_PARTY.md`와 릴리스 zip의 `THIRD_PARTY_NOTICES.txt`에 있습니다.

이 프로그램에는 보증이 없습니다. 모니터에 명령을 보내므로 본인 책임 아래 쓰세요. Windows는 Microsoft의 상표이며, 이 프로젝트는 Microsoft나 다른 밝기 도구 제작자와 관계가 없습니다.
