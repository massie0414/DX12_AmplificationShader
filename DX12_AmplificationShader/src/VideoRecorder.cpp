#include "VideoRecorder.h"

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <codecapi.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")

namespace
{
    template <typename T>
    void SafeRelease(T*& p)
    {
        if (p)
        {
            p->Release();
            p = nullptr;
        }
    }
}

VideoRecorder::~VideoRecorder()
{
    Close();
}

bool VideoRecorder::Open(const std::wstring& path, UINT width, UINT height, UINT fps)
{
    m_width  = width;
    m_height = height;
    m_fps    = fps;

    if (FAILED(MFStartup(MF_VERSION)))
    {
        return false;
    }
    m_mfStarted = true;

    IMFAttributes* attr = nullptr;
    MFCreateAttributes(&attr, 1);
    attr->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    HRESULT hr = MFCreateSinkWriterFromURL(path.c_str(), nullptr, attr, &m_writer);
    SafeRelease(attr);
    if (FAILED(hr))
    {
        return false;
    }

    // 出力: H.264
    IMFMediaType* outType = nullptr;
    MFCreateMediaType(&outType);
    outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    outType->SetUINT32(MF_MT_AVG_BITRATE, 3500 * 1000);
    outType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    outType->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
    MFSetAttributeSize(outType, MF_MT_FRAME_SIZE, width, height);
    MFSetAttributeRatio(outType, MF_MT_FRAME_RATE, fps, 1);
    MFSetAttributeRatio(outType, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    hr = m_writer->AddStream(outType, &m_stream);
    SafeRelease(outType);
    if (FAILED(hr))
    {
        return false;
    }

    // 入力: 上から下へ並んだ RGB32 (BGRA)
    IMFMediaType* inType = nullptr;
    MFCreateMediaType(&inType);
    inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    inType->SetUINT32(MF_MT_DEFAULT_STRIDE, width * 4); // 正のストライド = トップダウン
    MFSetAttributeSize(inType, MF_MT_FRAME_SIZE, width, height);
    MFSetAttributeRatio(inType, MF_MT_FRAME_RATE, fps, 1);
    MFSetAttributeRatio(inType, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    hr = m_writer->SetInputMediaType(m_stream, inType, nullptr);
    SafeRelease(inType);
    if (FAILED(hr))
    {
        return false;
    }

    return SUCCEEDED(m_writer->BeginWriting());
}

bool VideoRecorder::WriteFrame(const uint8_t* bgra)
{
    if (!m_writer)
    {
        return false;
    }

    const DWORD size = m_width * m_height * 4;
    IMFMediaBuffer* buffer = nullptr;
    if (FAILED(MFCreateMemoryBuffer(size, &buffer)))
    {
        return false;
    }
    BYTE* dst = nullptr;
    buffer->Lock(&dst, nullptr, nullptr);
    memcpy(dst, bgra, size);
    buffer->Unlock();
    buffer->SetCurrentLength(size);

    IMFSample* sample = nullptr;
    MFCreateSample(&sample);
    sample->AddBuffer(buffer);
    const LONGLONG duration = 10'000'000LL / m_fps;
    sample->SetSampleTime(static_cast<LONGLONG>(m_frameIndex) * duration);
    sample->SetSampleDuration(duration);

    HRESULT hr = m_writer->WriteSample(m_stream, sample);
    SafeRelease(sample);
    SafeRelease(buffer);
    ++m_frameIndex;
    return SUCCEEDED(hr);
}

void VideoRecorder::Close()
{
    if (m_writer)
    {
        m_writer->Finalize();
        SafeRelease(m_writer);
    }
    if (m_mfStarted)
    {
        MFShutdown();
        m_mfStarted = false;
    }
}

void DrawCaption(uint8_t* bgra, UINT width, UINT height, const wchar_t* line1, const wchar_t* line2)
{
    const int boxX = 24;
    const int boxH = 92;
    const int boxY = static_cast<int>(height) - boxH - 24;

    // 文字幅を測ってから帯の幅を決める
    HDC        dc  = CreateCompatibleDC(nullptr);
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth       = static_cast<LONG>(width);
    bmi.bmiHeader.biHeight      = -static_cast<LONG>(height); // トップダウン
    bmi.bmiHeader.biPlanes      = 1;
    bmi.bmiHeader.biBitCount    = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void*   bits = nullptr;
    HBITMAP dib  = CreateDIBSection(dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ oldBmp = SelectObject(dc, dib);

    HFONT font1 = CreateFontW(-34, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                              CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Yu Gothic UI");
    HFONT font2 = CreateFontW(-24, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                              CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Yu Gothic UI");

    SIZE s1{}, s2{};
    HGDIOBJ oldFont = SelectObject(dc, font1);
    GetTextExtentPoint32W(dc, line1, static_cast<int>(wcslen(line1)), &s1);
    SelectObject(dc, font2);
    GetTextExtentPoint32W(dc, line2, static_cast<int>(wcslen(line2)), &s2);
    const int boxW = std::max(s1.cx, s2.cx) + 40;

    // 帯を半透明に暗くする (フレーム側で直接計算)
    for (int y = std::max(boxY, 0); y < std::min(boxY + boxH, static_cast<int>(height)); ++y)
    {
        uint8_t* row = bgra + static_cast<size_t>(y) * width * 4;
        for (int x = boxX; x < std::min(boxX + boxW, static_cast<int>(width)); ++x)
        {
            for (int c = 0; c < 3; ++c)
            {
                row[x * 4 + c] = static_cast<uint8_t>(row[x * 4 + c] * 0.35f);
            }
        }
    }

    // フレームを DIB にコピーして文字を描き、書き戻す
    memcpy(bits, bgra, static_cast<size_t>(width) * height * 4);
    SetBkMode(dc, TRANSPARENT);
    SelectObject(dc, font1);
    SetTextColor(dc, RGB(255, 255, 255));
    TextOutW(dc, boxX + 20, boxY + 10, line1, static_cast<int>(wcslen(line1)));
    SelectObject(dc, font2);
    SetTextColor(dc, RGB(200, 215, 235));
    TextOutW(dc, boxX + 20, boxY + 54, line2, static_cast<int>(wcslen(line2)));
    GdiFlush();
    memcpy(bgra, bits, static_cast<size_t>(width) * height * 4);

    SelectObject(dc, oldFont);
    SelectObject(dc, oldBmp);
    DeleteObject(font1);
    DeleteObject(font2);
    DeleteObject(dib);
    DeleteDC(dc);
}

bool SaveBmp(const std::wstring& path, const uint8_t* bgra, UINT width, UINT height)
{
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"wb") != 0 || !f)
    {
        return false;
    }
    const DWORD imageSize = width * height * 4;

    BITMAPFILEHEADER fh{};
    fh.bfType    = 0x4D42; // 'BM'
    fh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    fh.bfSize    = fh.bfOffBits + imageSize;

    BITMAPINFOHEADER ih{};
    ih.biSize        = sizeof(ih);
    ih.biWidth       = static_cast<LONG>(width);
    ih.biHeight      = -static_cast<LONG>(height); // トップダウン
    ih.biPlanes      = 1;
    ih.biBitCount    = 32;
    ih.biCompression = BI_RGB;
    ih.biSizeImage   = imageSize;

    fwrite(&fh, sizeof(fh), 1, f);
    fwrite(&ih, sizeof(ih), 1, f);
    fwrite(bgra, imageSize, 1, f);
    fclose(f);
    return true;
}
