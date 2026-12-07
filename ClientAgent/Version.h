// Version.h - クライアントのバージョン (ClientAgent.rc とプログラムの両方で使う)
//   更新するときは 3 か所とも同じ数字にそろえること。
//   コントローラの「クライアント更新」はこの FileVersion を読んで、送るファイルのバージョンを確認する。
#pragma once
#define CLIENT_VERSION_NUM      2,6,0,0
#define CLIENT_VERSION_FILESTR  "2.6.0.0"
#define CLIENT_VERSION_STR      "2.6.0"
