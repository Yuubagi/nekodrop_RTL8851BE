<p align="center">
  <img src="../../app/assets/nekodrop.png" width="128" alt="nekodrop">
</p>

<h1 align="center">nekodrop</h1>

<p align="center">
  <b>ノートPCの内蔵 Wi-Fi カードを使って Windows でネイティブ AirDrop を送受信（Wi-Fi 接続も維持）—<br>さらに OPPO Share、Xiaomi Share、Google Quick Share、Huawei Share、LocalSend、ルールベースのクロスエコシステム中継にも対応。</b><br>
  外付け USB アダプタ不要、セキュアブート無効化不要、Linux VM 不要、Mac 不要。
</p>

<p align="center">
  <a href="../../README.md">简体中文</a> · <a href="README.zh-Hant.md">繁體中文</a> · <a href="README.en.md">English</a> · <b>日本語</b> · <a href="README.ko.md">한국어</a> · <a href="README.fr.md">Français</a> · <a href="README.es.md">Español</a> · <a href="README.ru.md">Русский</a> · <a href="README.uk.md">Українська</a>
</p>

<p align="center">
  <a href="https://nekodrop.studiozhe.com/">公式サイト</a> · <a href="../../../../releases/latest">ダウンロード</a> · <a href="../ARCHITECTURE.md">アーキテクチャ</a> · <a href="../COMPATIBILITY.md">対応カード一覧</a> · <a href="#wi-fi-カードを自分で対応させる">カードを対応させる</a> · <a href="../SPONSOR.md">ハードウェア補助</a> · <a href="../../CHANGELOG.md">変更履歴</a>
</p>

<p align="center">
  <a href="#コミュニティ"><img alt="QQ Group 1137780084" src="https://img.shields.io/badge/QQ%20Group-1137780084-12b7f5?logo=qq&logoColor=white"></a>
  <img alt="platform" src="https://img.shields.io/badge/platform-Windows%2010%20%7C%2011%20x64-0078d4">
  <img alt="speed" src="../badges/speed.svg">
  <img alt="protocols" src="../badges/protocols.svg">
  <img alt="card" src="../badges/card.svg">
  <img alt="license" src="https://img.shields.io/badge/license-GPL--2.0-blue">
  <a href="#スポンサー"><img alt="Sponsor" src="https://img.shields.io/badge/Sponsor-Buy%20Me%20a%20Coffee%20%7C%20Afdian-946ce6"></a>
</p>

<p align="center">
  <a href="https://trendshift.io/repositories/374013?utm_source=trendshift-badge&amp;utm_medium=badge&amp;utm_campaign=badge-trendshift-374013" target="_blank" rel="noopener noreferrer">
    <picture>
      <source media="(prefers-color-scheme: dark)" srcset="https://trendshift.io/api/badge/trendshift/repositories/374013/daily?language=C%23&amp;theme=dark"/>
      <img src="https://trendshift.io/api/badge/trendshift/repositories/374013/daily?language=C%23" alt="zheznanohana%2Fnekodrop | Trendshift" width="250" height="55"/>
    </picture>
  </a>
</p>

> [!CAUTION]
> **ウイルス・マルウェア警告**：NekoDrop の**公式配布元**はこのリポジトリの [GitHub Releases](https://github.com/zheznanohana/nekodrop/releases) と公式サイト **[nekodrop.studiozhe.com](https://nekodrop.studiozhe.com/)** のみであり、**その他のサイトや非公式ミラーは一切存在しません**。**`neko-drop.com` はマルウェア／トロイの木馬を配布する悪質な偽サイトです**（67 MB の `NekoDrop.v0.1.1.zip` を配布し、SmartScreen の回避と管理者権限の許可を誘導します）。**絶対にダウンロード・実行しないでください！**

<p align="center">
  <img src="../demo.gif" width="760" alt="実機デモ：内蔵 Intel AX201 で Wi-Fi 接続を維持したまま iPhone と Windows 11 間でネイティブ AirDrop を送受信">
  <br>
  <sub>実機デモ：アプリ未インストールの iPhone ↔ 内蔵 Intel AX201 搭載 Windows 11（Wi-Fi 常時オンライン）。</sub>
</p>

## 1つのアプリで6つの共有プロトコルを統合

| エコシステム / プロトコル | 相手デバイス | 相手アプリ不要？ | 説明 |
|---|---|---|---|
| **Apple AirDrop**（ネイティブ AWDL） | iPhone · iPad · Mac | ✅ ネイティブ不要 | Apple の AirDrop シートに直接表示。最大 **74.6 MB/s** 実測；**「連絡先のみ」**（Apple ID サインインまたは Mac 証明書インポート）および iOS / iPadOS 26.x に対応 |
| **OPPO Share**（実験的） | OPPO · OnePlus · realme | ✅ ネイティブ不要 | 同一 Wi-Fi LAN 内で BLE レーダー自動検出・高速双方向転送。プライバシー保護付き BLE 診断スキャナ内蔵（オプトイン） |
| **Xiaomi Share**（HyperOS / MIUI、実験的） | Xiaomi、Redmi、HyperOS / MIUI | ✅ 標準機能 | 初回のみ NekoDrop で QR コードから Xiaomi アカウントにログイン。以降は同一 LAN 内のネイティブ Lyra / mDNS で PC ↔ スマホの送受信ができ、都度の QR・ADB・Xiaomi PC Manager は不要です。実機検証：PC → スマホは Xiaomi 12S Ultra と 17 Pro Max、スマホ → PC は Xiaomi 12S Ultra と 17 Pro Max。旧端末向けの QR 受信も引き続き利用できます |
| **Google Quick Share**（実験的） | Pixel · Samsung · その他 Quick Share 内蔵 Android | ✅ ネイティブ不要 | 同一 LAN 内で双方向送受信（受信前に両端末の認証コードを確認）。スマホ側の公開範囲は「すべてのユーザー」に設定が必要。Wi-Fi Direct と連絡先モードは未対応（オプトイン；[#128](../../../../issues/128) で機種報告歓迎） |
| **Huawei Share**（実験的） | Huawei · HarmonyOS スマホ / タブレット | ✅ ネイティブ不要 | 同一 LAN 内で双方向送受信（初回は「すべての人に公開」設定が必要）。[anDrop](https://github.com/TakeruF/androp) の Huawei Share 実装（GPL-3.0）をベースにしており、Windows 実機での Huawei 端末検証は未実施（オプトイン） |
| **LocalSend**（v2、実験的） | Android · iOS · macOS · Windows · Linux | 相手に LocalSend が必要 | 相互 TLS クライアント証明書対応の汎用 LAN フォールバック。AirDrop と同じレーダー・送信 UI を共有（オプトイン） |
| **ルールベース・クロスエコシステム中継**（フロー図付き） | AirDrop ⇄ OPPO Share ⇄ LocalSend の任意組み合わせ | — | Windows PC をローカルのゼロ設定ブリッジに：デバイスごとに片方向/双方向ルールを設定し、一致する送信元のみ自動受信してシームレス中継（Quick Share と Huawei Share は現時点で中継対象外） |

## 主な特徴

- **最大 74.6 MB/s の高速ダイレクト転送：** v3 のネイティブ Rust AirDrop エンジンは同じ 846 MB のファイルで 74.6 MB/s（旧エンジン比 約 30% 高速）。Intel AX201 では双方向 53 MB/s、 846 MB を約 16 秒・ドロップ 0 で転送。連続送信も安定し、ロック解除中の iPhone の Wi-Fi を切断する BLE 干渉もなし（[ベンチマーク](#速度)）。
- **AirDrop 利用中も Wi-Fi オンライン維持：** Intel および MediaTek（MT7902 / MT7925 / MT7922）で**同時接続（Concurrent）モード**に対応し、1枚のカードで Wi-Fi と AirDrop を両立。標準で元の Windows MAC アドレスを維持（DHCP 固定 IP や MAC フィルタも継続動作）し、WPA/TKIP 混在など非対応暗号化のルータでは理由を表示して安全に Windows Wi-Fi へ復帰。
- **純ユーザーモード・カーネルドライバ不要：** UMDF レジスタプロキシドライバと 5 つのユーザーモード無線バックエンド（Intel / MediaTek / Realtek）で構成。**セキュアブート無効化・テスト署名モード不要**、万一の際もワンクリックで標準 Windows Wi-Fi へ復帰可能。
- **Windows ネイティブな操作感：** AirDrop 風レーダー UI、Windows 11 第一階層エクスプローラ右クリック（**nekodrop で送信**）、画面端のドロップウィンドウ（ファイル・URL・Web 画像を 1 台または複数台へ送信）、Ctrl+V 貼り付け送信（ファイル/スクショ/テキスト）、既定の送信先、Windows 共有シート連携、トースト通知プレビュー＆ワンクリックコピー、非対応ファイル/フォルダの分かりやすい案内カード（[対応ファイル形式](../FILE-TYPES.md)）、送信待ちリストの一括クリア。
- **実験的高スループットスイッチ（既定オフ）：** Intel 同時接続モードで **Wi-Fi 6 (HE)** 接続と **データプレーン高速化**（64 スロット STA RX Block Ack 並べ替え + デュアル非同期 TAP ライタ、マルチ接続下り実測 156–200 Mbps）を選択可能。
- **入れておけば手間いらず：** 単一インストーラ、自動アップデータ内蔵（Stable / Preview 切替、GitHub ミラー・SHA-256 検証対応）、サービス異常自動復旧、高リスク実験機能はすべて既定オフ。

## 現在のアーキテクチャ

[![nekodrop · 現在のアーキテクチャ · C# / Rust / C++](../architecture.svg)](../ARCHITECTURE.md)

[アーキテクチャ概要](../ARCHITECTURE.md) · [仕組み](../HOW-IT-WORKS.md)

## 速度

**v3 ネイティブ AirDrop エンジン**（`v3.0.0+`）：同じ 846 MB のファイル・同じ iPhone で、旧エンジン 57.3 MB/s に対し v3 は **74.6 MB/s**、約 30% 高速（別の回では 68.8 MB/s）。

Intel AX201、Windows 11、`v2.2.9+`、高スループットモード（HE80 + MTU 1500）での実測値：

| 方向 | 速度 | テスト条件 |
|---|---|---|
| PC → iPhone | **53.00 MB/s**（50.55 MiB/s） | 846 MB を 15.97 秒、Block Ack 99.85%、ドロップ 0 |
| iPhone → PC | 正味 **53.28 MB/s**（50.81 MiB/s）· エンドツーエンド 49.66 MB/s | 846 MB を正味 15.84 秒 / 全体 17.00 秒、ドロップ 0 |

Intel AX211（`v2.4.1+`、AX210 ファミリ A-MPDU 修正後）：PC → iPhone コミュニティ実測 **約 20–58 MB/s**（修正前 0.3–4 MB/s、[#133](../../../../pull/133) 参照）。

その他の検証値：Realtek RTL8852CE 約 **24.5 MB/s**（オンデマンド）；MediaTek MT7902 双方向 A-MPDU 受信約 **15 MB/s**；Intel 同時接続モード（データプレーン高速化有効）マルチ接続 Wi-Fi 下り実測 **156–200 Mbps**。計測方法は [docs/TESTING.md](../TESTING.md)。

## 対応 Wi-Fi カード

外付け USB アダプタは不要で、ノートPC やマザーボード内蔵の PCIe / CNVi Wi-Fi カードをそのまま利用します。実機検証と実測スループットに基づき 5 段階で評価しています：

| ランク | 判定基準 |
|---|---|
| <img src="../badges/tier-diamond.png" alt="Diamond" height="24"> | Wi-Fi 同時接続 + 双方向 AirDrop 安定、かつ実測 **送受信とも 20 MB/s 以上**（ベンチマーク記録あり） |
| <img src="../badges/tier-platinum.png" alt="Platinum" height="24"> | Wi-Fi 同時接続 + 双方向 AirDrop 安定動作、かつ Windows Wi-Fi へ正常復帰 |
| <img src="../badges/tier-gold.png" alt="Gold" height="24"> | オンデマンドモードで双方向 AirDrop 安定動作、かつ Windows Wi-Fi へ正常復帰 |
| <img src="../badges/tier-silver.png" alt="Silver" height="24"> | 実機で双方向 AirDrop を確認済みだが、既知の制限あり、または単一機での初期検証のみ |
| <img src="../badges/tier-bronze.png" alt="Bronze" height="24"> | ドライバ内蔵・ビルド通過、またはファームウェア / DMA 起動まで確認済み（Apple 端末との送受信未検証） |
| <img src="../badges/tier-unsupported.png" alt="Unsupported" height="24"> | アップストリームのファームウェアまたはオープンなユーザーモード経路が存在しない |

| ベンダー | バックエンド | カード | モード | ランク |
|---|---|---|---|---|
| **Intel** | `iwxradio` | AX201（一般的な Qu/QuZ CNVi、`43F0` など） · AX211（標準） | 同時 Wi-Fi / オンデマンド | <img src="../badges/tier-diamond.png" alt="Diamond" height="24"> |
| **Intel** | `iwxradio` | AX200 · AX210 · AX203（Arrow Lake） · AX411 / Killer AX1690 · 9560 · 9462 | 同時 Wi-Fi / オンデマンド | <img src="../badges/tier-platinum.png" alt="Platinum" height="24"> |
| **Intel** | `iwxradio` | 希少な AX201 SoF/HR2 バリアント（[詳細](../AX201-SOF.md)、`7AF0` + `SUBSYS_00748086`） | 同時 Wi-Fi / オンデマンド | <img src="../badges/tier-silver.png" alt="Silver" height="24"><br><sub>ch 149 では自動で 20 MHz</sub> |
| **Intel** | `iwxradio` | AX211（Meteor Lake CNVi、`8086:7E40`、Ma） | 同時 Wi-Fi / オンデマンド | <img src="../badges/tier-silver.png" alt="Silver" height="24"><br><sub>単機検証、ch 149 以外で低速</sub> |
| **Intel** | `iwxradio` | BE201（Wi-Fi 7、CNVi、`8086:A840`） | 同時（実験的）/ オンデマンド | <img src="../badges/tier-silver.png" alt="Silver" height="24"><br><sub>同時受信で停滞、再接続時 FW 再起動</sub> |
| **Intel** | `iwxradio` | BE200（Wi-Fi 7、MLD、`8086:272B`） | 同時接続（実験的）/ オンデマンド | <img src="../badges/tier-silver.png" alt="Silver" height="24"><br><sub>異チャネル同時接続で受信ピーク 25.8 MB/s・Wi-Fi 維持、送信 約 2.5 MB/s</sub> |
| **Intel** | `iwxradio` | AX211（Panther Lake、Sc CNVi、`8086:E440` サブシステム `0094`、GF 無線） | 同時接続 / オンデマンド | <img src="../badges/tier-silver.png" alt="Silver" height="24"><br><sub>1 台で双方向確認済み、速度記録なし</sub> |
| **Intel** | `iwxradio` | BE211（Wi-Fi 7、Panther Lake、Sc CNVi、`8086:E440`、WH 無線） | 同時接続（実験的）/ オンデマンド | <img src="../badges/tier-silver.png" alt="Silver" height="24"><br><sub>送信ピーク 24.6 MB/s・持続 18 MB/s 以上、受信 23.8 MB/s</sub> |
| **MediaTek / AMD** | `mtradio` | MT7925 / AMD RZ717 | 5 GHz 同時 Wi-Fi / オンデマンド | <img src="../badges/tier-diamond.png" alt="Diamond" height="24"> |
| **MediaTek / AMD** | `mtradio` | MT7902 | 5 GHz 同時 Wi-Fi / オンデマンド | <img src="../badges/tier-platinum.png" alt="Platinum" height="24"> |
| **MediaTek / AMD** | `mtradio` | MT7927 / AMD RZ738（`14C3:7927` / `6639` / `0738`、Wi-Fi 7） | オンデマンド | <img src="../badges/tier-silver.png" alt="Silver" height="24"><br><sub>実験的、1 枚で実機検証</sub> |
| **MediaTek / AMD** | `mtkradio` | MT7922 / AMD RZ616 | 5 GHz 同時 Wi-Fi/ オンデマンド | <img src="../badges/tier-diamond.png" alt="Diamond" height="24"> |
| **MediaTek / AMD** | `mtkradio` | MT7921 / AMD RZ608 | オンデマンド | <img src="../badges/tier-silver.png" alt="Silver" height="24"><br><sub>双方向動作、送信は約 0.5 MB/s</sub> |
| **MediaTek** | `mtkradio` | MT7920 (`14C3:7920`) | オンデマンド | <img src="../badges/tier-silver.png" alt="Silver" height="24"><br><sub>実験的。1 台で双方向を確認</sub> |
| **Realtek** | `devourer` | RTL8852CE | オンデマンド | <img src="../badges/tier-gold.png" alt="Gold" height="24"> |
| **Realtek** | `rtw89radio` | [RTL8922AE（`10EC:8922`、Wi-Fi 7）](../RTL8922AE.md) | オンデマンドのみ | <img src="../badges/tier-gold.png" alt="Gold" height="24"><br><sub>実測 22–33 MB/s</sub> |
| **Realtek** | `rtw89radio` | [RTL8851BE（`10EC:B851`、`SUBSYS_E100105B`、`REV_00`）](../RTL8851BE.md) | オンデマンド・同一チャネル同時接続（実験的） | <img src="../badges/tier-silver.png" alt="Silver" height="24"><br><sub>日本で1台を実測。チャネル6の同時接続と屋内44のオンデマンドで双方向転送に成功</sub> |
| **Realtek** | `devourer` | RTL8852BE（`10EC:B852` / `B85B`） | オンデマンド | <img src="../badges/tier-silver.png" alt="Silver" height="24"><br><sub>1 台で実測、双方向 32–40 MB/s</sub> |
| **Realtek** | `devourer` | RTL8822CE (`10EC:C822`) | オンデマンド | <img src="../badges/tier-silver.png" alt="Silver" height="24"><br><sub>1 台で双方向を実測、フレーム集約は未対応</sub> |
| その他 | — | Qualcomm、Broadcom、Lunar Lake の Intel BE211（`8086:A840`）、旧 Intel 9260 / 9560（第8–9世代）、USB アダプタ | — | <img src="../badges/tier-unsupported.png" alt="Unsupported" height="24"> |

> **昇格と降格：** 該当基準を満たす実機診断レポートと速度計測を提出すれば昇格（Bronze → Silver → Gold → Platinum → Diamond）します。深刻なリグレッションが長期未修正の場合は降格されることがあります。
> 一覧にないカードは AWDL 非対応です。全 PCI ID・ファームウェア・移植ガイド：**[対応カード互換性](../COMPATIBILITY.md)** · **[カード状況と新カード移植](../CARDS.md)**。

## Wi-Fi カードを自分で対応させる

お使いのカードが一覧にない場合、リポジトリ付属の [**`add-wifi-card` スキル**](../../.agents/skills/add-wifi-card/SKILL.md) またはオープンソースの [**`wifi-card-adapter` エージェント**](../../.claude/agents/wifi-card-adapter.md) を利用できます。

- **スキル**は手順書です：チップとリビジョンを特定し、既存バックエンドの流用可否や移植箇所を判断して、ビルド・双方向 AirDrop・Windows Wi-Fi 復帰まで段階的に進めます（起動 → 高速化 [Block Ack / A-MPDU](../../.agents/skills/add-wifi-card/references/throughput.md) → 同時接続 → スリープ/スキャン/復帰安定性、および[所有者とのリモート実機検証フロー](../../.agents/skills/add-wifi-card/references/field-testing.md)付き）。
- **エージェント**はそのスキルを一気通貫で実行します：ハードウェア ID や issue を読み、編集前に評価してオフラインテストを実行し、変更点と所有者向けテスト手順をまとめます。明示的に確認しない限り、ローカル PC へドライバをインストールしたり無線を開始したりしません。

1. リポジトリをクローンし、コーディングアシスタントで `nekodrop` ルートを開きます（スキルは同梱済みで追加インストール不要）。

   ```powershell
   git clone https://github.com/zheznanohana/nekodrop.git
   cd nekodrop
   ```

2. **デバイスマネージャー → ネットワークアダプター → プロパティ → 詳細 → ハードウェア ID** から先頭の完全な ID をコピーし、Windows バージョンを控えます（[診断レポート](../SUPPORT.md#reporting-a-problem-the-diagnostic-report)でも取得可能）。
3. Claude Code では「use wifi-card-adapter to adapt my card」または `/add-wifi-card`、Codex では `$add-wifi-card` を実行します。他のアシスタントでは [`.agents/skills/add-wifi-card/SKILL.md`](../../.agents/skills/add-wifi-card/SKILL.md) を参照してください。
4. 自分で作業したくない場合は [**New Wi-Fi card** テンプレート](../../../../issues/new?template=new_card.yml) からハードウェア ID と診断レポートを投稿してください。

> Use `add-wifi-card` to assess and adapt my Wi-Fi card. Its hardware ID is `<full hardware ID>` and my Windows version and build are `<version and build>`. First check whether an existing backend applies, with two-way AirDrop in On-Demand mode as the initial goal.

実際の対応可否は Windows 実機での検証結果に依存します。コミュニティ向けにカードを購入して移植・検証する場合は、**[ハードウェア補助プログラムと収支記録](../SPONSOR.md)** から補助を申請できます。

## インストールと復旧

> [!WARNING]
> **免責事項：** nekodrop のインストールおよび使用では Wi-Fi カードのドライバやシステムネットワークコンポーネントを置き換え・制御するため、Wi-Fi の不具合、ドライバ競合、その他のシステムトラブルが生じる可能性があります。**インストールやアップグレードの前に、Windows のシステム復元ポイントを作成することを強く推奨します**（スタートメニューで「復元ポイントの作成」を検索 → システムドライブの保護を有効化 →「作成」をクリック）あわせて重要データのバックアップも行ってください。本ソフトウェアは「現状のまま」無保証で提供され、利用に伴うリスクおよび損害は利用者自身の責任となります。

1. 動作要件：**Windows 10 2004+ / Windows 11 x64**、対応 Wi-Fi カード、Bluetooth 有効化。
2. **[Releases](../../../../releases/latest)** または公式サイト **[nekodrop.studiozhe.com](https://nekodrop.studiozhe.com/)** から `nekodrop-<version>-setup.exe` をダウンロードして実行します。（インストーラは現在コード署名なしのため、Windows SmartScreen が表示されたら **「詳細情報」→「実行」** をクリックしてください。詳細は[プライバシー説明](../PRIVACY.md)を参照）
3. タスクトレイの紫の猫アイコンをクリックして **受信を許可** をオンにし、iPhone の AirDrop を **すべての人（10分間）** に設定します（または Apple ID サインインで **連絡先のみ** を利用）。
4. **OPPO Share**、**Xiaomi Share**、**Quick Share**、**Huawei Share**、**LocalSend**、**中継ルール** を使うには **設定 → 共有と中継** から有効にします。（プレビュー版 2.7.4 以降の新規インストールでは AirDrop のみ有効なため、先に **設定 → プラグイン** で対象モジュールを有効化してください。アップデート時は既存設定を維持します）

**問題が起きたらワンクリック復旧：** スタートメニュー → **nekodrop - restore Windows Wi-Fi** で即座に Windows 標準ドライバへ戻せます。詳細は [トラブルシューティング](../SUPPORT.md)。

## スクリーンショット

<table>
  <tr>
    <td align="center"><img src="../screenshots/main-radar.png" width="260" alt="メイン画面：レーダー"><br><sub>レーダー上の周辺デバイス</sub></td>
    <td align="center"><img src="../screenshots/send.png" width="230" alt="送信ウィンドウ"><br><sub>右クリック → nekodrop で送信</sub></td>
    <td align="center"><img src="../screenshots/wifi.png" width="240" alt="Wi-Fi ウィンドウ"><br><sub>nekodrop の Wi-Fi 管理</sub></td>
  </tr>
</table>

その他のスクリーンショットと機能一覧：[使い方ガイド](../USAGE.md)。

## ドキュメント

| ドキュメント | 内容 |
|---|---|
| [使い方ガイド](../USAGE.md) | 全機能、インストール詳細、動作モード、Wi-Fi 暗号化、連絡先のみ、Android / LocalSend / 中継、更新とアンインストール |
| [トラブルシューティング](../SUPPORT.md) | よくある問題、ワンクリック復旧、匿名化診断レポートの生成 |
| [対応カード互換性](../COMPATIBILITY.md) · [カード状況](../CARDS.md) | 全 PCI ID、ファームウェア、個別ノート、新カード移植ガイド |
| [対応ファイル形式](../FILE-TYPES.md) | ファイル・フォルダ送信のルールと制限 |
| [アーキテクチャ概要](../ARCHITECTURE.md) · [仕組み](../HOW-IT-WORKS.md) | Rust の構成図、内部構造、開発状況、ソースからのビルド |
| [クレジット](../CREDITS.md) | コントリビューター、上流コード出典、ライセンス |
| [ハードウェア補助プログラムと収支記録](../SPONSOR.md) | Wi-Fi カード購入補助の規約・申請手順・公開収支ログ |
| [モジュール作成ガイド](../MODULE-GUIDE.md) · [モジュール仕様](../PLUGINS.md) | モジュール作成、権限と設定、プラグインストア登録 |
| [プライバシー](../PRIVACY.md) | nekodrop の通信先と送信データ |
| [変更履歴](../../CHANGELOG.md) | Stable / Preview の全リリース履歴 |

## コミュニティ

実機テストの共有や相談は nekodrop ユーザー QQ グループへ：**1137780084**

<p>
  <img src="../community/qq-group.jpg" width="240" alt="nekodrop QQ グループ QR コード（番号 1137780084）">
</p>

コミュニティリンク：[LINUX DO](https://linux.do/)。

## コントリビューター

[@ZyphrZero](https://github.com/ZyphrZero) が [AX201 SoF/HR2 バリアント](../AX201-SOF.md) で双方向 AirDrop・チャネル幅・Wi-Fi モードを実機検証しました。

[@BaiBaiAi](https://github.com/BaiBaiAi), [@XXD051030](https://github.com/XXD051030), [@GGBond-cer](https://github.com/GGBond-cer), [@DaiJiequn](https://github.com/DaiJiequn), [@sh17632](https://github.com/sh17632), [@YiHoooong](https://github.com/YiHoooong), [@Yanlyn](https://github.com/Yanlyn), [@lincoo2019](https://github.com/lincoo2019), [@CarzyBilly](https://github.com/CarzyBilly), [@Aobing-code](https://github.com/Aobing-code), [@Futaoj](https://github.com/Futaoj), [@Benson5650](https://github.com/Benson5650), [@FaithAluten](https://github.com/FaithAluten), [@CaoLiang114](https://github.com/CaoLiang114), [@LiGonghao3](https://github.com/LiGonghao3), [@Zhanyuanium](https://github.com/Zhanyuanium), [@fysdm](https://github.com/fysdm), [@xiaohei2333](https://github.com/xiaohei2333), [@dddd-zdf](https://github.com/dddd-zdf), [@xiaoyueRX](https://github.com/xiaoyueRX), [@GUOLTAI](https://github.com/GUOLTAI), [@leod86](https://github.com/leod86), [@jebhi](https://github.com/jebhi) およびログや実機フィードバックを送ってくださった皆さまに感謝します。詳細は [クレジット](../CREDITS.md#contributors)。

UI 翻訳（繁体字中国語、日本語、韓国語、フランス語、スペイン語、ロシア語、ウクライナ語）は [Crowdin](https://crowdin.com/project/nekodrop) で共同管理しています。新規文言はまず AI で下訳され未承認状態となるため、ネイティブスピーカーの方の校正・改善を歓迎します。

不具合報告は[診断レポート](../SUPPORT.md#reporting-a-problem-the-diagnostic-report)を添えて [Issues](../../../../issues) へどうぞ。

## スポンサー

いただいたご支援は、コミュニティ貢献者が新カードの移植・実機検証のために Wi-Fi カードを購入する費用の補助に優先的に充てられます。規約と収支履歴は **[ハードウェア補助プログラムと収支記録](../SPONSOR.md)** で公開しています。

<a href="https://buymeacoffee.com/nanohana"><img alt="Buy Me a Coffee" src="https://img.shields.io/badge/Buy%20Me%20a%20Coffee-nanohana-FFDD00?style=for-the-badge&logo=buymeacoffee&logoColor=black"></a>
<a href="https://afdian.com/a/nanohana"><img alt="Afdian" src="https://img.shields.io/badge/Afdian-nanohana-946ce6?style=for-the-badge"></a>

## ライセンス

**GPL-2.0**（[LICENSE](../../LICENSE)）；同梱のサードパーティコンポーネントは各自のライセンスに従います（[詳細](../CREDITS.md#license)）。

### 免責事項

- **独立プロジェクトおよび商標について**：nekodrop は独立したオープンソースプロジェクトであり、Apple、Microsoft、Google、Huawei、Xiaomi、OPPO、vivo、Honor、Intel、MediaTek、Realtek その他の端末・チップベンダーとは一切関係がなく、承認や支援も受けていません。AirDrop、iPhone、iPad、Mac は Apple Inc. の商標、Windows は Microsoft Corporation の商標、Intel は Intel Corporation の商標、Quick Share、Huawei Share、Xiaomi Share、LocalSend 等の名称は各権利者に帰属します（互換性説明のためのみ記載）。
- **相互運用研究と法令遵守**：本プロジェクトは公開済みのオープンソースドライバ・公開プロトコル情報・相互運用性研究のみに基づいて開発されており、秘密保持契約（NDA）下の非公開コードや内部資料は一切含みません。利用者は居住地域の電波法・ネットワーク関連法令を遵守してください。
- **任意アカウント・プラグイン・配布元の境界**：「連絡先のみ」などの任意サインイン機能は利用者の選択によりローカル端末から公式サービスへ直接接続するものであり、本プロジェクトが認証情報や転送ファイルを収集・保存・中継することはありません。サードパーティ製プラグイン・テーマ、および本リポジトリの [GitHub Releases](https://github.com/zheznanohana/nekodrop/releases) および公式サイト [nekodrop.studiozhe.com](https://nekodrop.studiozhe.com/) 以外から配布されたバイナリはすべて各提供者の責任であり、本プロジェクトとは無関係です。
- **無保証**：nekodrop は動作中にユーザーモードプロキシ経由で Wi-Fi アダプタを一時的に制御する実験的ソフトウェアであり、GPL-2.0 に基づき無保証（AS IS）で提供されます。利用に伴う通信断、システム不具合、データ損失、互換性問題等のリスクはすべて利用者の自己責任となります。

## Star 推移

<a href="https://star-history.com/#zheznanohana/nekodrop&Date">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="https://api.star-history.com/svg?repos=zheznanohana/nekodrop&type=Date&theme=dark" />
    <source media="(prefers-color-scheme: light)" srcset="https://api.star-history.com/svg?repos=zheznanohana/nekodrop&type=Date" />
    <img alt="Star History Chart" src="https://api.star-history.com/svg?repos=zheznanohana/nekodrop&type=Date" />
  </picture>
</a>
