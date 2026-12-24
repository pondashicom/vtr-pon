# VTR-PON ATEM add-on for Mac

## 導入と接続

Mac版 VTR-PON 3.0.0-beta.4 のATEM連携で、USB接続に加えてLAN接続と入力切り替え通知を使えます。Apple Silicon、macOS 15以降が対象です。Blackmagic DesignのATEM Switchers Software for Macを別途インストールしてください。

1. 「設定」→「アドオン」でMac用の `.vtrponaddon` を選び、利用条件を確認して再起動します。0.3.0からの更新も同じ手順です。
2. 「設定」→「ATEM連携」で接続方式を選びます。初期設定はUSBです。LANの場合はATEM本体のIPv4アドレスを入力し、接続を開始します。macOSから求められたらローカルネットワークへのアクセスを許可します。
3. アドレスを照合できない場合は操作を停止して切断します。接続先を確認してから再接続してください。

LAN経路の確認時はUSBケーブルを外してください。実機での入力切り替えと切断復帰は、本番の前に試験環境で確認してください。

## Installation and connection

Use VTR-PON 3.0.0-beta.4 for Mac on Apple Silicon with macOS 15 or later.
Install Blackmagic Design ATEM Switchers Software for Mac separately.

1. In Settings > Add-ons, install the Mac package, review the terms and restart.
   Use the same steps to update from 0.3.0.
2. In ATEM settings, keep USB (default) or select LAN, enter the switcher's IPv4
   address and connect. Allow local network access if macOS prompts you.
3. If the app cannot verify the address, it stops control and disconnects.
   Check the target before reconnecting.

Unplug USB when checking the LAN path. Test input changes and reconnection
on your hardware before using the switcher live. Hardware validation is pending.

## Building from source

From `3/mac`, use the official ATEM SDK for Mac and run
`bash scripts/macos/build-atem.sh "/path/to/ATEM SDK/Mac OS X"`.
The script builds the add-on and runs a disconnected ABI test.
Run `bash scripts/macos/test-atem.sh` for simulated host tests.

The add-on code uses the MIT license. The package includes the MIT terms
and the ATEM SDK notice. Install the vendor runtime separately.
