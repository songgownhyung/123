#include "pch.h"            // 또는 "stdafx.h"
#include "CMainDlg.h"
#include "afxdialogex.h"

#include <pylon/PylonIncludes.h>
#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>
#include <opencv2/imgcodecs.hpp>
#include <algorithm>
#include <string>
#include <vector>
#include <sstream>

#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")

using std::max;
using std::min;
using namespace Pylon;

// ====== 서버 설정(원하는 IP/포트로 변경) ======
static std::wstring g_serverHost = L"127.0.0.1"; // 같은 PC면 127.0.0.1, 원격이면 서버 IP
static int          g_serverPort = 5000;
static std::wstring g_serverPath = L"/predict";

// (참고용 상수. 최종 판정은 baseline으로 수행)
static const double kClientThreshold = 0.90;

// pylon 전역 객체
static CInstantCamera        g_cam;
static CImageFormatConverter g_conv;
static CPylonImage           g_img;
static bool                  g_pylonInited = false;

// ==== Forward Declarations ====
static bool GrabOneBGR_FromPylon(cv::Mat& outBgr);
static bool SendCurrentFrameToServer(std::wstring* resp_out);
static bool ReadAllWinHttp(HINTERNET hRequest, std::wstring* out);
static bool FindValue(const std::wstring& js, const std::wstring& key, size_t& posOut);
static bool JsonGetBool(const std::wstring& js, const std::wstring& key, bool& val);
static bool JsonGetNumber(const std::wstring& js, const std::wstring& key, double& val);
static bool JsonGetString(const std::wstring& js, const std::wstring& key, std::wstring& val);
static bool SendMultipartWinHttp(const std::wstring& host, INTERNET_PORT port, const std::wstring& path,
    const std::string& body, const std::string& boundary,
    std::wstring* response, bool https);
static bool PostImageBytesWinHTTP(const std::wstring& host, INTERNET_PORT port, const std::wstring& path,
    const std::vector<unsigned char>& jpgBytes, const std::wstring& wfileName,
    std::wstring* response, bool https);

// 배지 그리기
static void DrawDetectionBadge(CStatic& target, const CString& text, bool danger);

// ===================== MFC 표준 =====================
#ifdef _DEBUG
#define new DEBUG_NEW
#endif

IMPLEMENT_DYNAMIC(CMainDlg, CDialogEx)

CMainDlg::CMainDlg(CWnd* pParent /*=nullptr*/)
    : CDialogEx(IDD_DIALOG1, pParent)
{
}

CMainDlg::~CMainDlg()
{
    StopCamera();
}

void CMainDlg::DoDataExchange(CDataExchange* pDX)
{
    CDialogEx::DoDataExchange(pDX);
    DDX_Control(pDX, IDC_CAM_VIEW, m_camView);
    DDX_Control(pDX, IDC_DET_VIEW, m_detView);
    DDX_Control(pDX, IDC_SENSOR_LED, m_sensorLed);
    DDX_Control(pDX, IDC_EDIT_LOG, m_log);
    DDX_Control(pDX, IDC_BTN_START, m_btnStart);
    DDX_Control(pDX, IDC_BTN_STOP, m_btnStop);
    DDX_Control(pDX, IDC_BTN_CLOSE, m_btnClose);
    DDX_Control(pDX, IDC_BTN_CONNECT, m_btnConnect);
}

BEGIN_MESSAGE_MAP(CMainDlg, CDialogEx)
    ON_BN_CLICKED(IDC_BTN_START, &CMainDlg::OnBnClickedBtnStart)
    ON_BN_CLICKED(IDC_BTN_STOP, &CMainDlg::OnBnClickedBtnStop)
    ON_BN_CLICKED(IDC_BTN_CLOSE, &CMainDlg::OnBnClickedBtnClose)
    ON_BN_CLICKED(IDC_BTN_CONNECT, &CMainDlg::OnBnClickedBtnConnect)
    ON_WM_TIMER()
    ON_WM_SIZE()
END_MESSAGE_MAP()

BOOL CMainDlg::OnInitDialog()
{
    CDialogEx::OnInitDialog();

    {
        CRect rc; m_camView.GetClientRect(&rc);
        SafeSetBitmap(m_camView, CreateSolidBitmap(RGB(230, 230, 230), CSize(rc.Width(), rc.Height()), false));
    }
    {
        CRect rc; m_detView.GetClientRect(&rc);
        SafeSetBitmap(m_detView, CreateSolidBitmap(RGB(230, 230, 230), CSize(rc.Width(), rc.Height()), false));
    }
    SafeSetBitmap(m_sensorLed, CreateSolidBitmap(RGB(180, 180, 180), CSize(100, 100), true));

    m_btnConnect.SetWindowTextW(L"Connect");

    AppendLog(L"프로그램 시작");
    SetUiState(false, false);

    CRect rc; GetClientRect(&rc);
    LayoutControls(rc.Width(), rc.Height());
    return TRUE;
}

// ===== UI & 상태 =====
void CMainDlg::SetUiState(bool connected, bool running)
{
    m_connected = connected;
    m_running = running;

    m_btnStart.EnableWindow(connected && !running);
    m_btnStop.EnableWindow(connected && running);
    m_btnClose.EnableWindow(connected && !running);
    m_btnConnect.EnableWindow(!running);

    m_btnConnect.SetWindowTextW(connected ? L"Disconnect" : L"Connect");

    COLORREF c = connected ? RGB(60, 180, 75) : RGB(180, 180, 180);
    SafeSetBitmap(m_sensorLed, CreateSolidBitmap(c, CSize(100, 100), true));

    if (running) SetTimer(1, 600, nullptr); else KillTimer(1);
}

void CMainDlg::AppendLog(const CString& s)
{
    CString cur; m_log.GetWindowTextW(cur);
    if (!cur.IsEmpty()) cur += L"\r\n";
    SYSTEMTIME t; GetLocalTime(&t);
    CString line; line.Format(L"[%02d:%02d:%02d] %s", t.wHour, t.wMinute, t.wSecond, s.GetString());
    cur += line;
    m_log.SetWindowTextW(cur);
    m_log.LineScroll(9999);
}

// ===== 버튼 =====
void CMainDlg::OnBnClickedBtnStart()
{
    // 1) 카메라 연결 보장
    if (!m_connected)
    {
        AppendLog(L"카메라 연결 시도...");
        if (!StartCamera(0)) {
            AppendLog(L"[ERROR] 카메라 열기 실패");
            return;
        }
        AppendLog(L"카메라 연결 완료");
        SetUiState(true, false);
    }

    // 2) 현재 프레임 캡처 → 서버 송신
    AppendLog(L"서버 업로드(현재 프레임) 시작...");
    std::wstring resp;
    if (!SendCurrentFrameToServer(&resp)) {
        AppendLog(L"[ERROR] 업로드 실패(네트워크/인코딩/그랩 문제)");
        return;
    }

    // 3) 서버 응답(JSON 파싱)
    bool isFire_srv = false;
    double conf = 0.0;
    std::wstring clazz_srv, savedPath;

    (void)JsonGetString(resp, L"class", clazz_srv);
    (void)JsonGetNumber(resp, L"confidence", conf);
    (void)JsonGetBool(resp, L"is_fire", isFire_srv);
    (void)JsonGetString(resp, L"saved_image", savedPath);

    // === [핵심 변경] Baseline 기반 최종 판정 ===
    // 첫 응답(conf)을 baseline(FIRE 기준)으로 잠그고,
    // 이후에는 conf >= baseline -> fire,  미만 -> normal
    std::wstring finalClazz;
    bool finalIsFire = false;

    if (!m_baselineSet) {
        // 첫 응답: baseline 잠금 + FIRE로 간주
        m_baselineConf = conf;
        m_baselineSet = true;
        finalClazz = L"fire";
        finalIsFire = true;
        AppendLog(L"[Baseline] 첫 confidence를 FIRE 기준으로 잠금");
    }
    else {
        // 이후 응답: baseline과 비교
        finalIsFire = (conf >= m_baselineConf);
        finalClazz = finalIsFire ? L"fire" : L"normal";
    }

    // 로그(+baseline 표시)
    {
        CString line;
        line.Format(L"서버 응답: (srv class=%s)  conf=%.4f  baseline=%.4f  --> FINAL class=%s, is_fire=%s",
            clazz_srv.c_str(),
            conf,
            m_baselineConf,
            finalClazz.c_str(),
            finalIsFire ? L"true" : L"false");
        AppendLog(line);
        if (!savedPath.empty()) {
            AppendLog(CString(L"saved_image: ") + savedPath.c_str());
        }
        AppendLog(CString(L"[RAW] ") + resp.c_str());
    }

    // === 결과에 맞춰 LED/우측 패널 갱신 ===
    COLORREF led = finalIsFire ? RGB(220, 50, 50) : RGB(60, 180, 75);
    SafeSetBitmap(m_sensorLed, CreateSolidBitmap(led, CSize(100, 100), true));

    CString badge;
    if (m_baselineSet) {
        badge.Format(L"%s  %.1f%%  ",
            finalClazz.c_str(), conf * 100.0, m_baselineConf * 100.0);
    }
    else {
        badge.Format(L"%s  %.1f%% (baseline locked)", finalClazz.c_str(), conf * 100.0);
    }
    DrawDetectionBadge(m_detView, badge, finalIsFire);

    // 4) 감지 ‘실행’ 상태 진입
    AppendLog(L"감지 시작");
    SetUiState(true, true);
}

static void DrawDetectionBadge(CStatic& target, const CString& text, bool danger)
{
    CRect rc; target.GetClientRect(&rc);
    int w = max(1, rc.Width());
    int h = max(1, rc.Height());

    COLORREF bg = RGB(230, 230, 230);
    COLORREF fg = danger ? RGB(220, 60, 60) : RGB(60, 160, 80);
    COLORREF txt = RGB(255, 255, 255);

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h; // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP hbm = CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!hbm || !bits) return;

    HDC hdc = ::CreateCompatibleDC(nullptr);
    HGDIOBJ oldObj = ::SelectObject(hdc, hbm);

    HBRUSH brBg = ::CreateSolidBrush(bg);
    RECT r{ 0,0,w,h };
    ::FillRect(hdc, &r, brBg); ::DeleteObject(brBg);

    int pad = 18;
    int bw = w - pad * 2;
    int bh = 72;
    RECT rb{ pad, pad, pad + bw, pad + bh };
    HBRUSH brBadge = ::CreateSolidBrush(fg);
    ::FillRect(hdc, &rb, brBadge); ::DeleteObject(brBadge);

    HFONT hFont = (HFONT)::GetStockObject(DEFAULT_GUI_FONT);
    LOGFONT lf{};
    ::GetObject(hFont, sizeof(LOGFONT), &lf);
    lf.lfHeight = -28;
    lf.lfWeight = FW_BOLD;
    HFONT hBig = ::CreateFontIndirect(&lf);
    HFONT hOldF = (HFONT)::SelectObject(hdc, hBig);

    ::SetBkMode(hdc, TRANSPARENT);
    ::SetTextColor(hdc, txt);
    ::DrawText(hdc, text, text.GetLength(), &rb, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    ::SelectObject(hdc, hOldF);
    ::DeleteObject(hBig);
    ::SelectObject(hdc, oldObj);
    ::DeleteDC(hdc);

    HBITMAP prevBmp = (HBITMAP)target.SetBitmap(hbm);
    if (prevBmp) ::DeleteObject(prevBmp);
}

void CMainDlg::OnBnClickedBtnStop()
{
    AppendLog(L"감지 중지");
    SetUiState(true, false);
}

void CMainDlg::OnBnClickedBtnClose()
{
    AppendLog(L"연결 종료");
    StopCamera();
    SetUiState(false, false);

    // Baseline 초기화
    m_baselineSet = false;
    m_baselineConf = 0.0;
    AppendLog(L"[Baseline] 초기화됨");
}

void CMainDlg::OnBnClickedBtnConnect()
{
    if (!m_connected) {
        AppendLog(L"카메라 연결 시도...");
        if (StartCamera(0)) {
            AppendLog(L"카메라 연결 완료");
            SetUiState(true, false);
        }
        else {
            AppendLog(L"카메라 연결 실패");
        }
    }
    else {
        AppendLog(L"카메라 연결 해제");
        StopCamera();
        SetUiState(false, false);

        // Baseline 초기화
        m_baselineSet = false;
        m_baselineConf = 0.0;
        AppendLog(L"[Baseline] 초기화됨");
    }
}

// ===== 타이머 =====
void CMainDlg::OnTimer(UINT_PTR id)
{
    if (id == 1 && m_running) {
        // 필요 시 주기 동작 추가
    }
    else if (id == m_camTimerId && m_connected) {
        GrabAndShowFrame();
    }
    CDialogEx::OnTimer(id);
}

// ===== 레이아웃 =====
void CMainDlg::OnSize(UINT nType, int cx, int cy)
{
    CDialogEx::OnSize(nType, cx, cy);
    if (::IsWindow(m_camView.GetSafeHwnd()))
        LayoutControls(cx, cy);
}

void CMainDlg::LayoutControls(int cx, int cy)
{
    const int pad = 16;
    const int gap = 16;
    const int sBtnW = 84, sBtnH = 34;

    int leftColW = max(360, (int)(cx * 0.42));
    int rightColW = cx - (pad * 3) - leftColW;
    if (rightColW < 280) {
        rightColW = 280;
        leftColW = max(280, cx - (pad * 3) - rightColW);
    }

    int camH = max(270, (int)(cy * 0.38));
    int detH = max(220, (int)(cy * 0.32));

    m_camView.MoveWindow(pad, pad, leftColW, camH);

    int rightX = pad * 2 + leftColW;
    m_detView.MoveWindow(rightX, pad, rightColW, detH);

    int topBlocksH = max(camH, detH);
    int smallBtnY = pad + topBlocksH + 10;

    int twoW = sBtnW * 2 + gap;
    int sStartX = rightX + max(0, (rightColW - twoW) / 2);
    int sStopX = sStartX + sBtnW + gap;

    m_btnStart.MoveWindow(sStartX, smallBtnY, sBtnW, sBtnH);
    m_btnStop.MoveWindow(sStopX, smallBtnY, sBtnW, sBtnH);

    int bigBtnY = smallBtnY + 50;
    int halfW = (cx - pad * 3) / 2;

    m_btnConnect.MoveWindow(pad, bigBtnY, halfW, 44);
    m_btnClose.MoveWindow(pad * 2 + halfW, bigBtnY, halfW, 44);

    int ledSize = max(90, min(120, cy / 6));
    int sensorX = cx - pad - ledSize;
    int sensorY = cy - pad - ledSize;
    m_sensorLed.MoveWindow(sensorX, sensorY - 10, ledSize, ledSize);

    int logTop = bigBtnY + 60;
    int logW = max(200, cx - (pad * 3) - ledSize);
    int logH = max(80, cy - logTop - pad - 10);
    m_log.MoveWindow(pad, logTop, logW, logH);
}

// ===== 비트맵 유틸 =====
void CMainDlg::SafeSetBitmap(CStatic& ctrl, HBITMAP hbm)
{
    HBITMAP old = (HBITMAP)ctrl.SetBitmap(hbm);
    if (old) ::DeleteObject(old);
}

HBITMAP CMainDlg::CreateSolidBitmap(COLORREF color, CSize size, bool circle)
{
    CDC dcScreen; dcScreen.CreateIC(L"DISPLAY", nullptr, nullptr, nullptr);
    CDC dc; dc.CreateCompatibleDC(&dcScreen);

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = size.cx;
    bmi.bmiHeader.biHeight = -size.cy; // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP hbm = CreateDIBSection(dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ old = dc.SelectObject(hbm);

    HBRUSH br = ::CreateSolidBrush(color);
    RECT r{ 0,0,size.cx,size.cy };

    if (circle) {
        HBRUSH bg = ::CreateSolidBrush(RGB(255, 255, 255));
        ::FillRect(dc, &r, bg); ::DeleteObject(bg);
        HPEN pn = (HPEN)::GetStockObject(NULL_PEN);
        HGDIOBJ op = ::SelectObject(dc, pn);
        HGDIOBJ ob = ::SelectObject(dc, br);
        ::Ellipse(dc, 0, 0, size.cx, size.cy);
        ::SelectObject(dc, ob);
        ::SelectObject(dc, op);
    }
    else {
        ::FillRect(dc, &r, br);
    }
    ::DeleteObject(br);

    dc.SelectObject(old);
    return hbm;
}

// ======================================================================
// ===============      Basler pylon 백엔드 구현부       =================
// ======================================================================

bool CMainDlg::StartCamera(int /*index 무시*/)
{
    try {
        if (!g_pylonInited) {
            PylonInitialize();
            g_pylonInited = true;
        }

        g_cam.Attach(CTlFactory::GetInstance().CreateFirstDevice());
        g_cam.Open();

        g_conv.OutputPixelFormat = PixelType_BGR8packed;
        g_conv.OutputBitAlignment = OutputBitAlignment_MsbAligned;

        g_cam.StartGrabbing(GrabStrategy_LatestImageOnly);

        SetTimer(m_camTimerId, 33, nullptr);
        return true;
    }
    catch (const GenericException& e) {
        AppendLog(CString(L"pylon 오류: ") + CString(e.GetDescription()));
        return false;
    }
}

void CMainDlg::StopCamera()
{
    KillTimer(m_camTimerId);

    try {
        if (g_cam.IsGrabbing()) g_cam.StopGrabbing();
        if (g_cam.IsOpen())     g_cam.Close();
    }
    catch (...) { /* 무시 */ }

    if (g_pylonInited) {
        try { PylonTerminate(); }
        catch (...) {}
        g_pylonInited = false;
    }
}

void CMainDlg::GrabAndShowFrame()
{
    if (!g_cam.IsGrabbing()) return;

    try {
        CGrabResultPtr ptr;
        if (g_cam.RetrieveResult(5, ptr, TimeoutHandling_Return))
        {
            if (ptr && ptr->GrabSucceeded())
            {
                g_conv.Convert(g_img, ptr);
                const uint8_t* buf = reinterpret_cast<const uint8_t*>(g_img.GetBuffer());
                const int w = static_cast<int>(g_img.GetWidth());
                const int h = static_cast<int>(g_img.GetHeight());

                cv::Mat bgr(h, w, CV_8UC3, const_cast<uint8_t*>(buf));

                HBITMAP hbm = MatToHBITMAP_BGRA(bgr, m_camView);
                if (hbm) SafeSetBitmap(m_camView, hbm);
            }
        }
    }
    catch (const GenericException& e) {
        AppendLog(CString(L"그랩 오류: ") + CString(e.GetDescription()));
    }
}

// === 단발 프레임 캡처(BGR Mat 획득)
static bool GrabOneBGR_FromPylon(cv::Mat& outBgr)
{
    outBgr.release();
    if (!g_cam.IsGrabbing()) return false;

    try {
        CGrabResultPtr ptr;
        if (!g_cam.RetrieveResult(15, ptr, TimeoutHandling_Return)) return false;
        if (!ptr || !ptr->GrabSucceeded()) return false;

        g_conv.Convert(g_img, ptr);
        const uint8_t* buf = reinterpret_cast<const uint8_t*>(g_img.GetBuffer());
        const int w = static_cast<int>(g_img.GetWidth());
        const int h = static_cast<int>(g_img.GetHeight());
        if (!buf || w <= 0 || h <= 0) return false;

        cv::Mat bgr_view(h, w, CV_8UC3, const_cast<uint8_t*>(buf));
        outBgr = bgr_view.clone();
        return !outBgr.empty();
    }
    catch (...) {
        return false;
    }
}

// === JPEG로 인코딩 후 서버 업로드(멀티파트/form-data)
static bool SendCurrentFrameToServer(std::wstring* resp_out)
{
    if (resp_out) resp_out->clear();

    cv::Mat bgr;
    if (!GrabOneBGR_FromPylon(bgr)) return false;

    std::vector<unsigned char> jpg;
    std::vector<int> params = { cv::IMWRITE_JPEG_QUALITY, 90 };
    if (!cv::imencode(".jpg", bgr, jpg, params)) return false;

    SYSTEMTIME st; GetLocalTime(&st);
    wchar_t wfn[128];
    swprintf(wfn, 128, L"frame_%04d%02d%02d_%02d%02d%02d_%03d.jpg",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);

    bool use_https = (g_serverPort == 443);

    std::wstring resp;
    bool ok = PostImageBytesWinHTTP(g_serverHost, (INTERNET_PORT)g_serverPort, g_serverPath,
        jpg, wfn, &resp, use_https);
    if (ok && resp_out) *resp_out = resp;
    return ok;
}

HBITMAP CMainDlg::MatToHBITMAP_BGRA(const cv::Mat& bgr, const CStatic& target)
{
    if (bgr.empty()) return nullptr;

    CRect rc; target.GetClientRect(&rc);
    int dstW = max(1, rc.Width());
    int dstH = max(1, rc.Height());

    cv::Mat resized, bgra;
    if (bgr.size() != cv::Size(dstW, dstH))
        cv::resize(bgr, resized, cv::Size(dstW, dstH), 0, 0, cv::INTER_LINEAR);
    else
        resized = bgr;
    cv::cvtColor(resized, bgra, cv::COLOR_BGR2BGRA);

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = dstW;
    bmi.bmiHeader.biHeight = -dstH;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP hbm = CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!hbm || !bits) return nullptr;

    memcpy(bits, bgra.data, (size_t)dstW * dstH * 4);
    return hbm;
}

// ===== WinHTTP 유틸 =====
static bool ReadAllWinHttp(HINTERNET hRequest, std::wstring* out)
{
    out->clear();
    if (!hRequest) return false;
    DWORD avail = 0;
    do {
        DWORD got = 0;
        if (!WinHttpQueryDataAvailable(hRequest, &avail)) return false;
        if (avail == 0) break;

        std::vector<char> buf(avail);
        if (!WinHttpReadData(hRequest, buf.data(), avail, &got)) return false;
        int wlen = MultiByteToWideChar(CP_UTF8, 0, buf.data(), (int)got, nullptr, 0);
        std::wstring w(wlen, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, buf.data(), (int)got, &w[0], wlen);
        out->append(w);
    } while (avail > 0);
    return true;
}

static bool SendMultipartWinHttp(const std::wstring& host, INTERNET_PORT port, const std::wstring& path,
    const std::string& body, const std::string& boundary,
    std::wstring* response, bool https)
{
    HINTERNET hSession = WinHttpOpen(L"MFC-PredictClient/1.0",
        WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return false;

    HINTERNET hConnect = WinHttpConnect(hSession, host.c_str(), port, 0);
    if (!hConnect) { WinHttpCloseHandle(hSession); return false; }

    DWORD flags = https ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"POST", path.c_str(),
        nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hRequest) { WinHttpCloseHandle(hConnect); WinHttpCloseHandle(hSession); return false; }

    std::wstring hdr = L"Content-Type: multipart/form-data; boundary=";
    hdr += std::wstring(boundary.begin(), boundary.end());
    if (!WinHttpAddRequestHeaders(hRequest, hdr.c_str(), (DWORD)-1,
        WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE)) {
        WinHttpCloseHandle(hRequest); WinHttpCloseHandle(hConnect); WinHttpCloseHandle(hSession); return false;
    }

    BOOL ok = WinHttpSendRequest(hRequest,
        WINHTTP_NO_ADDITIONAL_HEADERS, 0,
        (LPVOID)body.data(), (DWORD)body.size(),
        (DWORD)body.size(), 0)
        && WinHttpReceiveResponse(hRequest, nullptr);

    bool ret = false;
    if (ok) {
        if (response) ret = ReadAllWinHttp(hRequest, response);
        else ret = true;
    }

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return ret;
}

static bool PostImageBytesWinHTTP(const std::wstring& host, INTERNET_PORT port, const std::wstring& path,
    const std::vector<unsigned char>& jpgBytes, const std::wstring& wfileName,
    std::wstring* response, bool https)
{
    std::string filename(wfileName.begin(), wfileName.end());
    std::string boundary = "----MFCBoundary7e8f9a";
    std::string head =
        "--" + boundary + std::string("\r\n") +
        "Content-Disposition: form-data; name=\"file\"; filename=\"" + filename + "\"\r\n"
        "Content-Type: application/octet-stream\r\n\r\n";
    std::string tail = "\r\n--" + boundary + "--\r\n";

    std::string body;
    body.reserve(head.size() + jpgBytes.size() + tail.size());
    body.append(head);
    body.insert(body.end(),
        reinterpret_cast<const char*>(jpgBytes.data()),
        reinterpret_cast<const char*>(jpgBytes.data() + jpgBytes.size()));
    body.append(tail);

    return SendMultipartWinHttp(host, port, path, body, boundary, response, https);
}

// ===== 아주 가벼운 JSON 키 추출기 =====
static bool FindValue(const std::wstring& js, const std::wstring& key, size_t& posOut)
{
    std::wstring pat = L"\"" + key + L"\"";
    size_t p = js.find(pat);
    if (p == std::wstring::npos) return false;
    p = js.find(L":", p);
    if (p == std::wstring::npos) return false;
    posOut = p + 1;
    return true;
}

static bool JsonGetBool(const std::wstring& js, const std::wstring& key, bool& val)
{
    size_t p; if (!FindValue(js, key, p)) return false;
    while (p < js.size() && iswspace(js[p])) ++p;
    if (js.compare(p, 4, L"true") == 0) { val = true;  return true; }
    if (js.compare(p, 5, L"false") == 0) { val = false; return true; }
    return false;
}

static bool JsonGetNumber(const std::wstring& js, const std::wstring& key, double& val)
{
    size_t p; if (!FindValue(js, key, p)) return false;
    while (p < js.size() && iswspace(js[p])) ++p;
    wchar_t* end = nullptr;
    val = wcstod(js.c_str() + p, &end);
    return (end != (js.c_str() + p));
}

static bool JsonGetString(const std::wstring& js, const std::wstring& key, std::wstring& val)
{
    size_t p; if (!FindValue(js, key, p)) return false;
    while (p < js.size() && iswspace(js[p])) ++p;
    if (p >= js.size() || js[p] != L'\"') return false;
    ++p;
    size_t q = js.find(L"\"", p);
    if (q == std::wstring::npos) return false;
    val = js.substr(p, q - p);
    return true;
}
