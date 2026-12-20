#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif

// 記事・動画用の録画機能 (起動オプション --record で使用)。
// Media Foundation の Sink Writer で H.264 / MP4 に書き出す。外部ライブラリは不要。

#include <windows.h>
#include <cstdint>
#include <string>

struct IMFSinkWriter;

class VideoRecorder
{
public:
    ~VideoRecorder();

    bool Open(const std::wstring& path, UINT width, UINT height, UINT fps);
    // bgra: 上から下へ並んだ 32bit BGRA ピクセル (pitch = width * 4)
    bool WriteFrame(const uint8_t* bgra);
    void Close();

private:
    IMFSinkWriter* m_writer      = nullptr;
    DWORD          m_stream      = 0;
    UINT           m_width       = 0;
    UINT           m_height      = 0;
    UINT           m_fps         = 30;
    UINT64         m_frameIndex  = 0;
    bool           m_mfStarted   = false;
};

// 画面左下に半透明の帯と 2 行のキャプションを描く (GDI)
void DrawCaption(uint8_t* bgra, UINT width, UINT height, const wchar_t* line1, const wchar_t* line2);

// 32bit BGRA (上から下) を BMP ファイルとして保存する
bool SaveBmp(const std::wstring& path, const uint8_t* bgra, UINT width, UINT height);
