//
//    Copyright (C) 2026
//

#pragma once

#include "MoqiUiStyle.h"

#include <LibIME2/src/ComObject.h>
#include <LibIME2/src/ImeWindow.h>

#include <cstdint>
#include <string>
#include <vector>

namespace Ime {
class EditSession;
}

namespace Moqi {

struct CandidateUiItem {
    std::wstring text;
    std::wstring comment;

    bool operator==(const CandidateUiItem& other) const {
        return text == other.text && comment == other.comment;
    }

    bool operator!=(const CandidateUiItem& other) const {
        return !(*this == other);
    }

    std::wstring combinedText() const {
        if (comment.empty()) {
            return text;
        }
        return text + L" " + comment;
    }
};

class CandidateWindow
    : public Ime::ImeWindow,
      public Ime::ComObject<Ime::ComInterface<ITfCandidateListUIElement>> {
public:
    CandidateWindow(Ime::TextService* service, Ime::EditSession* session);

    STDMETHODIMP GetDescription(BSTR* pbstrDescription);
    STDMETHODIMP GetGUID(GUID* pguid);
    STDMETHODIMP Show(BOOL bShow);
    STDMETHODIMP IsShown(BOOL* pbShow);

    STDMETHODIMP GetUpdatedFlags(DWORD* pdwFlags);
    STDMETHODIMP GetDocumentMgr(ITfDocumentMgr** ppdim);
    STDMETHODIMP GetCount(UINT* puCount);
    STDMETHODIMP GetSelection(UINT* puIndex);
    STDMETHODIMP GetString(UINT uIndex, BSTR* pbstr);
    STDMETHODIMP GetPageIndex(UINT* puIndex, UINT uSize, UINT* puPageCnt);
    STDMETHODIMP SetPageIndex(UINT* puIndex, UINT uPageCnt);
    STDMETHODIMP GetCurrentPage(UINT* puPage);

    void add(CandidateUiItem item, wchar_t selKey);
    void clear();
    void setCandPerRow(int n);
    void setCandSpacing(int spacing);
    void setCurrentSel(int sel);
    void setUseCursor(bool use);
    void setPreeditText(std::wstring text);
    void setPreeditCursor(int cursor);
    void setCommentFont(HFONT font);
    void setBackgroundColor(COLORREF color);
    void setHighlightColor(COLORREF color);
    void setTextColor(COLORREF color);
    void setHighlightTextColor(COLORREF color);
    void setCommentColor(COLORREF color);
    void setCommentHighlightColor(COLORREF color);
    void setUiStyle(const CandidateUiStyle& style);
    const CandidateUiStyle& uiStyle() const { return uiStyle_; }
    void setEffectiveDpi(int dpi);
    int effectiveDpi() const { return windowDpi(); }
    int scaledPx(int dip) const;
    int scaledCaretGapY() const { return scaledPx(uiStyle_.caretGapY); }
    int scaledCaretGapX() const { return scaledPx(uiStyle_.caretGapX); }
    void syncOwner(Ime::EditSession* session);
    void beginBatchUpdate();
    void endBatchUpdate();
    void measureLayout();
    int measuredWidth() const { return measuredWidth_; }
    int measuredHeight() const { return measuredHeight_; }
    void resetStickyWidth() { sessionStickyWidth_ = 0; }
    void moveWindowTo(int x, int y);
    void commitGeometryAndPaint(int x, int y, int width, int height, bool showWindow, bool contentDirty);
    void recalculateSize() override;

protected:
    ~CandidateWindow(void) override;

    LRESULT wndProc(UINT msg, WPARAM wp, LPARAM lp) override;

private:
    void onPaint();
    void paintItemBackground(uint32_t* pixels, int bufW, int bufH, int index, const RECT& itemRc);
    void paintItemText(HDC hdc, int index, const RECT& itemRc);
    void itemRect(int index, RECT& rect) const;
    int itemWidth(int index) const;
    int itemTextWidth(int index) const;
    int itemCommentWidth(int index) const;
    std::wstring formatSelKey(wchar_t key) const;
    int windowDpi() const;
    int frameInset() const;
    void syncDwmFrame();
    void ensureLabelFont();
    void releaseLabelFont();
    int hitTestCandidate(POINT pt) const;
    void onLButtonDown(WPARAM wp, LPARAM lp);
    void onLButtonUp(WPARAM wp, LPARAM lp);
    void onMouseMove(WPARAM wp, LPARAM lp);
    void onMouseLeave();
    void onMouseWheel(WPARAM wp, LPARAM lp);
    void paintPreeditCursor(HDC hdc, const RECT& preeditRc);
    void applyWindowShape(bool redraw = false);
    void releaseBackBuffer();
    bool ensureBackBuffer(HDC refDc, int width, int height);

private:
    BOOL shown_;
    int selKeyWidth_;
    int textWidth_;
    int commentWidth_;
    int itemHeight_;
    int candPerRow_;
    int candSpacing_;
    int colSpacing_;
    int rowSpacing_;
    int padX_;
    int padY_;
    int itemPadX_;
    int itemPadY_;
    int labelGap_;
    int commentGap_;
    int borderWidth_;
    int borderRadius_;
    int minWidth_;
    int preeditHeight_;
    int preeditGap_;
    int contentTop_;
    COLORREF backgroundColor_;
    COLORREF highlightColor_;
    COLORREF textColor_;
    COLORREF highlightTextColor_;
    COLORREF commentColor_;
    COLORREF commentHighlightColor_;
    CandidateUiStyle uiStyle_;
    bool dwmCornerSupported_;
    bool dwmActive_;
    bool hasThickFrame_;
    bool dwmStateInitialized_;
    BOOL cachedDwmDarkMode_;
    DWORD cachedDwmCornerPref_;
    DWORD cachedDwmBorderAttr_;
    bool cachedDwmShadow_;
    int batchDepth_;
    int effectiveDpi_;
    int measuredWidth_;
    int measuredHeight_;
    int sessionStickyWidth_;
    HDC backDc_;
    HBITMAP backBmp_;
    HGDIOBJ backOldBmp_;
    uint32_t* backPixels_;
    int backW_;
    int backH_;
    HFONT labelFont_;
    LONG cachedLabelBaseHeight_;
    std::wstring cachedLabelBaseFace_;
    double cachedLabelScale_;
    std::wstring preedit_;
    int preeditCursor_;
    HFONT commentFont_;
    std::vector<wchar_t> selKeys_;
    std::vector<CandidateUiItem> items_;
    std::vector<int> itemTextWidths_;
    std::vector<int> itemCommentWidths_;
    std::vector<int> itemWidths_;
    int currentSel_;
    int pressedSel_;
    bool draggingWindow_;
    bool trackingMouse_;
    bool useCursor_;
};

} // namespace Moqi
