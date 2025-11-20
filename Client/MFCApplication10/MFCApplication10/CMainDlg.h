#pragma once
#include "afxdialogex.h"
#include "resource.h"      // IDD_DIALOG1, IDC_* 매크로
#include <memory>          // std::unique_ptr (필요시)

namespace cv { class Mat; }   // Mat만 전방 선언 (표시용)

// CMainDlg 대화 상자
class CMainDlg : public CDialogEx
{
    DECLARE_DYNAMIC(CMainDlg)

public:
    CMainDlg(CWnd* pParent = nullptr);
    virtual ~CMainDlg();

    enum { IDD = IDD_DIALOG1 };

protected:
    virtual void DoDataExchange(CDataExchange* pDX) override;
    virtual BOOL OnInitDialog() override;
    DECLARE_MESSAGE_MAP()

public: // 컨트롤 변수
    CStatic m_camView;     // IDC_CAM_VIEW
    CStatic m_detView;     // IDC_DET_VIEW
    CStatic m_sensorLed;   // IDC_SENSOR_LED
    CEdit   m_log;         // IDC_EDIT_LOG
    CButton m_btnStart;    // IDC_BTN_START
    CButton m_btnStop;     // IDC_BTN_STOP
    CButton m_btnClose;    // IDC_BTN_CLOSE
    CButton m_btnConnect;  // IDC_BTN_CONNECT

private: // 상태/유틸
    bool m_connected = false;
    bool m_running = false;

    void SetUiState(bool connected, bool running);
    void AppendLog(const CString& s);

    void    SafeSetBitmap(CStatic& ctrl, HBITMAP hbm);
    HBITMAP CreateSolidBitmap(COLORREF color, CSize size, bool circle = true);

    // ===== 카메라(pylon) =====
    // pylon 관련 객체는 .cpp에 정적 전역으로 두었으므로
    // 헤더에는 별도 멤버가 필요 없습니다.
    const UINT m_camTimerId = 2;   // 카메라 프레임 갱신 타이머

    bool    StartCamera(int index = 0);
    void    StopCamera();
    void    GrabAndShowFrame();
    HBITMAP MatToHBITMAP_BGRA(const cv::Mat& bgr, const CStatic& target);

    // ===== 레이아웃 =====
    void LayoutControls(int cx, int cy);

    // ===== Baseline 판정(핵심 추가) =====
    // 첫 응답의 confidence를 기준으로 잠그고 이후에는 해당 값과 비교하여
    // conf >= baseline -> fire, conf < baseline -> normal 로 판정
    bool   m_baselineSet = false;   // 첫 응답을 받았는지 여부
    double m_baselineConf = 0.0;     // 첫 응답의 confidence

public:
    // (선택) 외부에서 Baseline을 초기화하거나 조회하고 싶을 때 사용할 수 있는 헬퍼
    void   ResetBaseline() { m_baselineSet = false; m_baselineConf = 0.0; }
    bool   IsBaselineSet() const { return m_baselineSet; }
    double GetBaselineConf() const { return m_baselineConf; }

    // ===== 핸들러 =====
private:
    afx_msg void OnBnClickedBtnStart();
    afx_msg void OnBnClickedBtnStop();
    afx_msg void OnBnClickedBtnClose();
    afx_msg void OnBnClickedBtnConnect();
    afx_msg void OnTimer(UINT_PTR id);
    afx_msg void OnSize(UINT nType, int cx, int cy);
};
