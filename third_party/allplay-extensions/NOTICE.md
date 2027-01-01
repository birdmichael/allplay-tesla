# AllPlay extension sources

* [XiaoMiku01/allplay-tesla, 8843719](https://github.com/XiaoMiku01/allplay-tesla/tree/884371966ca26c0f523449d0a2a3ae8a1fd41a56) — BCM4359 chanspec parsing adapted in src/rootd/rootd_ap.c. Original code is covered by the accompanying MIT LICENSE.
* [taylorosie13/allplay-tesla, 6819bbc](https://github.com/taylorosie13/allplay-tesla/tree/6819bbccdd141ca7c1b6918050f5297ad41c6249) — sources for the USB transport, media panel, iAP2 file transfer, and location callbacks. Changes here include session arbitration, lifetime management, metadata handling and resource limits. Its root MIT notice is retained in LICENSE.
* The source headers for src/receiver/wired/ncm_codec.c and ncm_codec.h identify DashPlay (GPL-3.0). See the top-level GPL license.
* The included lwIP 2.2.0 subset was taken from that same revision. See third_party/lwip/COPYING for its copyright notice, conditions and disclaimer.

The receiver prints these notices and the lwIP license with --licenses.

* [DooperJ/MCU2-CarPlay 53bba5b](https://github.com/DooperJ/MCU2-CarPlay/tree/53bba5b6897d6e6705cdf139706d8f88ddb54674) — GPL-3.0, WebRTC APM build script, no_denormals.h, echo cancellation and retransmission design. The in-memory reference queue and processing budget are specific to this receiver. The optional static voice build includes WebRTC Audio Processing 2.1 and Abseil 20240722.0 notices.
* [MingSpace/allplay-tesla 4a2b80f](https://github.com/MingSpace/allplay-tesla/tree/4a2b80fb1c1be733310172aa5e6929feac61695c) — bounded retransmission tracker, adjusted for shorter deadlines, and onboard beacon checks.
* [leeyxq/allplay-tesla d636894](https://github.com/leeyxq/allplay-tesla/commit/d636894c5c7cc33943a6ea1167e3003db9313383) — receiver restart window. [MCU2-CarPlay Ultra d9f8662](https://github.com/qinxiaomiaomiaomiao-creator/MCU2-CarPlay/commit/d9f8662b22e54554e2bb8f57d3cacbdb9e5888b3) — visible-only video progress guard concept.
