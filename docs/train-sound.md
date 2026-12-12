# 열차의 주행음 설정 (`opentrainsim.json`)

주행음은 차량마다 바퀴와 레일을 시뮬레이션해 만듭니다(`docs/architecture.md` "주행음 합성"). 바퀴·레일 접촉, 레일·침목 진동, 바퀴 울림, 공기 소음이 소리를 냅니다. 이음매 소리가 어떻게 들리는지는 차량의 하부 구조(축중, 바퀴, 대차)에 따라 달라집니다. 열차 폴더에 `opentrainsim.json`을 두면 차량마다 그 값을 정할 수 있습니다.

- openBVE는 이 파일을 읽지 않습니다. 같은 열차 폴더를 openBVE에서도 그대로 쓸 수 있습니다.
- 파일이 없으면 모든 차량이 기본값(약 57 t 객차, 2축 대차 두 개)입니다.

## 예

```jsonc
// 무궁화호: 8200호대 전기기관차 + 객차
{
  "railSound": {
    "all":        { "axleSpacing": 2.5 },                        // 모든 차량
    "locomotive": { "axleLoad": 22, "wheelDiameter": 1.25, "unsprungMass": 1500 }, // 동력차
    "coach":      { "axleLoad": 12, "treadRoughness": 1.3, "wheelRing": 1.2 },     // 부수차
    "cars":       { "0": { "level": 1.1 } }                       // 0번(맨 앞) 차량만
  }
}
```

## 적용 순서

`all` → (`locomotive` 또는 `coach`) → `cars["번호"]` 순서로 겹칩니다. 뒤의 것이 앞의 값을 덮어씁니다.
- `locomotive`: `train.dat`에서 동력차인 차량(기관차, 동력객차)
- `coach`: 나머지(객차, 부수차)
- `cars`: 차량 번호(0이 맨 앞)
- 전체를 같게 하려면 `all`만 쓰면 됩니다.

## 항목

| 키 | 뜻 | 기본 |
|---|---|---|
| `axleLoad` | 축중(t). 바퀴 하중은 그 절반입니다. 무거울수록 이음매 충격이 큽니다 | 14.3 |
| `unsprungMass` | 바퀴 하나의 스프링 아래 질량(kg): 윤축 절반과 그에 딸린 차축·기어 몫. 클수록 충격이 크고 낮은 소리가 납니다 | 600 |
| `wheelDiameter` | 바퀴 지름(m). 작을수록 바퀴 울림이 높고, 기어음과 답면 거칠기의 주기도 바뀝니다 | 0.86 |
| `axleSpacing` | 대차 안 이웃 축 사이(m). 대차의 "따-당" 간격입니다 | 2.5 |
| `axlesPerBogie` | 대차당 축 수(2 또는 3) | 2 |
| `bogies` | 차량당 대차 수(1~3) | 2 |
| `bogieDistance` | 대차 중심 간 거리(m). 0이면 train.dat/extensions.cfg의 차축 위치 | 0 |
| `articulated` | 관절 대차: 차량 사이에 대차 하나를 두 차량이 공유(KTX 객차) | false |
| `wheelRing` | 바퀴 울림 배율. 이음매에서 나는 금속성 "딱"입니다 | 1 |
| `wheelDamping` | 바퀴 모드의 감쇠비 ζ(0이면 기본값). 크면 짧고 둔하고, 작으면 길게 울립니다 | 0 |
| `treadRoughness` | 바퀴 답면 거칠기 배율. 답면 제동(주철 제륜자) 차량은 거칠고, 디스크 제동 차량은 매끈합니다 | 1 |
| `gearTeeth` | 동력차 큰 기어 잇수. 기어음 = 바퀴 회전수 × 잇수 | 87 |
| `aero` | 공기 소음 배율 | 1 |
| `level` | 전체 크기 배율 | 1 |

선로 쪽 값(이음매 간격 `[sound] railJoints`, 이음매의 처짐·단차)은 열차가 아니라 선로의 성질이라 이 파일에 없습니다.

## 들어 보기

`ots_check --rail-sound <out.wav> [km/h] [거리 m] [량] [이음매 m] [열차 폴더]`가 지나가는 열차를 WAV로 만듭니다. 열차 폴더를 주면 그 열차의 `opentrainsim.json` 값으로 차량을 만듭니다(량 수가 열차보다 많으면 처음부터 반복). 게임에서는 `--camera fly:12,1.6`(선로 옆에 서서 보기)과 교통의 `at`·`speed`(달리는 채로 나타남, `docs/traffic.md`)로 들어 봅니다.
