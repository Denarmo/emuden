// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Windows PDF inspection and rasterization via Windows.Data.Pdf (WinRT), with
// pure-C++ embedded-JPEG fallback if WinRT PDF loading fails.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <roapi.h>
#include <windows.data.pdf.h>
#include <windows.foundation.h>
#include <windows.storage.streams.h>
#include <wrl.h>
#include <wrl/wrappers/corewrappers.h>

#include "den/base/files.h"
#include "den/platform/pdf.h"
#include "pdf_fallback.h"

namespace den::pal {

namespace {

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Wrappers::HStringReference;

namespace WF = ABI::Windows::Foundation;
namespace WSS = ABI::Windows::Storage::Streams;
namespace WDP = ABI::Windows::Data::Pdf;

struct RoScope {
    bool uninit = false;
    RoScope() {
        const HRESULT hr = RoInitialize(RO_INIT_MULTITHREADED);
        uninit = SUCCEEDED(hr);
    }
    ~RoScope() {
        if (uninit) {
            RoUninitialize();
        }
    }
};

struct HandleGuard {
    HANDLE handle = nullptr;
    ~HandleGuard() {
        if (handle) {
            CloseHandle(handle);
        }
    }
};

bool WaitHandle(HANDLE evt) {
    DWORD idx = 0;
    const HRESULT hr = CoWaitForMultipleHandles(0, 30000, 1, &evt, &idx);
    return SUCCEEDED(hr);
}

template <typename TResult, typename TOp, typename THandler>
HRESULT WaitOperation(TOp* op, TResult* out) {
    if (!op) {
        return E_POINTER;
    }
    HandleGuard evt{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    if (!evt.handle) {
        return HRESULT_FROM_WIN32(GetLastError());
    }
    auto handler = Callback<THandler>(
        [h = evt.handle](TOp*, WF::AsyncStatus) -> HRESULT {
            SetEvent(h);
            return S_OK;
        });
    HRESULT hr = op->put_Completed(handler.Get());
    if (FAILED(hr)) {
        return hr;
    }
    if (!WaitHandle(evt.handle)) {
        return E_FAIL;
    }
    ComPtr<WF::IAsyncInfo> info;
    if (SUCCEEDED(op->QueryInterface(IID_PPV_ARGS(&info)))) {
        WF::AsyncStatus status = WF::AsyncStatus::Started;
        if (SUCCEEDED(info->get_Status(&status)) && status != WF::AsyncStatus::Completed) {
            HRESULT err = E_FAIL;
            info->get_ErrorCode(&err);
            return FAILED(err) ? err : E_FAIL;
        }
    }
    return op->GetResults(out);
}

HRESULT WaitAction(WF::IAsyncAction* action) {
    if (!action) {
        return E_POINTER;
    }
    HandleGuard evt{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    if (!evt.handle) {
        return HRESULT_FROM_WIN32(GetLastError());
    }
    auto handler = Callback<WF::IAsyncActionCompletedHandler>(
        [h = evt.handle](WF::IAsyncAction*, WF::AsyncStatus) -> HRESULT {
            SetEvent(h);
            return S_OK;
        });
    HRESULT hr = action->put_Completed(handler.Get());
    if (FAILED(hr)) {
        return hr;
    }
    if (!WaitHandle(evt.handle)) {
        return E_FAIL;
    }
    ComPtr<WF::IAsyncInfo> info;
    if (SUCCEEDED(action->QueryInterface(IID_PPV_ARGS(&info)))) {
        WF::AsyncStatus status = WF::AsyncStatus::Started;
        if (SUCCEEDED(info->get_Status(&status)) && status != WF::AsyncStatus::Completed) {
            HRESULT err = E_FAIL;
            info->get_ErrorCode(&err);
            return FAILED(err) ? err : E_FAIL;
        }
    }
    return action->GetResults();
}

HRESULT CreateMemoryStream(ComPtr<WSS::IRandomAccessStream>& out_stream) {
    ComPtr<IInspectable> insp;
    HRESULT hr = RoActivateInstance(
        HStringReference(RuntimeClass_Windows_Storage_Streams_InMemoryRandomAccessStream).Get(),
        &insp);
    if (FAILED(hr)) {
        return hr;
    }
    return insp.As(&out_stream);
}

HRESULT LoadPdfDocument(const std::filesystem::path& path, ComPtr<WDP::IPdfDocument>& out_doc) {
    const auto bytes = ReadBinaryFile(path);
    if (!bytes || bytes->empty()) {
        return E_FAIL;
    }
    ComPtr<WSS::IRandomAccessStream> stream;
    HRESULT hr = CreateMemoryStream(stream);
    if (FAILED(hr)) {
        return hr;
    }
    ComPtr<WSS::IOutputStream> out_str;
    hr = stream->GetOutputStreamAt(0, &out_str);
    if (FAILED(hr)) {
        return hr;
    }
    ComPtr<WSS::IDataWriterFactory> writer_factory;
    hr = RoGetActivationFactory(
        HStringReference(RuntimeClass_Windows_Storage_Streams_DataWriter).Get(),
        IID_PPV_ARGS(&writer_factory));
    if (FAILED(hr)) {
        return hr;
    }
    ComPtr<WSS::IDataWriter> writer;
    hr = writer_factory->CreateDataWriter(out_str.Get(), &writer);
    if (FAILED(hr)) {
        return hr;
    }
    hr = writer->WriteBytes(static_cast<UINT32>(bytes->size()),
                            const_cast<BYTE*>(bytes->data()));
    if (FAILED(hr)) {
        return hr;
    }
    ComPtr<WF::IAsyncOperation<UINT32>> store_op;
    hr = writer->StoreAsync(&store_op);
    if (FAILED(hr)) {
        return hr;
    }
    UINT32 stored = 0;
    hr = WaitOperation<UINT32, WF::IAsyncOperation<UINT32>,
                       WF::IAsyncOperationCompletedHandler<UINT32>>(store_op.Get(), &stored);
    if (FAILED(hr)) {
        return hr;
    }
    ComPtr<WSS::IOutputStream> detached;
    writer->DetachStream(&detached);
    stream->Seek(0);

    ComPtr<WDP::IPdfDocumentStatics> statics;
    hr = RoGetActivationFactory(
        HStringReference(RuntimeClass_Windows_Data_Pdf_PdfDocument).Get(),
        IID_PPV_ARGS(&statics));
    if (FAILED(hr)) {
        return hr;
    }
    ComPtr<WF::IAsyncOperation<WDP::PdfDocument*>> load_op;
    hr = statics->LoadFromStreamAsync(stream.Get(), &load_op);
    if (FAILED(hr)) {
        return hr;
    }
    return WaitOperation<WDP::IPdfDocument*, WF::IAsyncOperation<WDP::PdfDocument*>,
                         WF::IAsyncOperationCompletedHandler<WDP::PdfDocument*>>(
        load_op.Get(), &out_doc);
}

} // namespace

Result<PdfInfo> InspectPdf(const std::filesystem::path& path) {
    RoScope ro;
    ComPtr<WDP::IPdfDocument> doc;
    if (SUCCEEDED(LoadPdfDocument(path, doc)) && doc) {
        UINT32 count = 0;
        if (SUCCEEDED(doc->get_PageCount(&count)) && count > 0) {
            PdfInfo info;
            info.page_count = static_cast<int>(count);
            ComPtr<WDP::IPdfPage> page;
            if (SUCCEEDED(doc->GetPage(0, &page)) && page) {
                WF::Size sz{};
                if (SUCCEEDED(page->get_Size(&sz)) && sz.Width > 1.0f && sz.Height > 1.0f) {
                    info.first_page_aspect = std::clamp(sz.Width / sz.Height, 0.25f, 4.0f);
                }
            }
            return info;
        }
    }
    return pdf_fallback::Inspect(path);
}

Result<PdfRenderedPage> RenderPdfPage(const std::filesystem::path& path, int page_index,
                                      const PdfRenderOptions& options) {
    if (page_index < 0) {
        return Status::Fail("invalid PDF page index");
    }
    RoScope ro;
    ComPtr<WDP::IPdfDocument> doc;
    if (SUCCEEDED(LoadPdfDocument(path, doc)) && doc) {
        UINT32 count = 0;
        if (FAILED(doc->get_PageCount(&count)) || static_cast<UINT32>(page_index) >= count) {
            return Status::Fail("PDF page index out of range");
        }
        ComPtr<WDP::IPdfPage> page;
        if (SUCCEEDED(doc->GetPage(static_cast<UINT32>(page_index), &page)) && page) {
            WF::Size sz{};
            if (FAILED(page->get_Size(&sz)) || sz.Width < 1.0f || sz.Height < 1.0f) {
                sz.Width = 612.0f;
                sz.Height = 792.0f;
            }
            const int max_side = std::clamp(options.max_side, 64, 4096);
            const float scale = static_cast<float>(max_side) / std::max(sz.Width, sz.Height);
            const UINT32 dst_w = std::max<UINT32>(1, static_cast<UINT32>(std::lround(sz.Width * scale)));
            const UINT32 dst_h = std::max<UINT32>(1, static_cast<UINT32>(std::lround(sz.Height * scale)));

            ComPtr<WSS::IRandomAccessStream> out_stream;
            if (SUCCEEDED(CreateMemoryStream(out_stream))) {
                ComPtr<IInspectable> opt_insp;
                ComPtr<WDP::IPdfPageRenderOptions> render_opts;
                if (SUCCEEDED(RoActivateInstance(
                        HStringReference(RuntimeClass_Windows_Data_Pdf_PdfPageRenderOptions).Get(),
                        &opt_insp)) &&
                    SUCCEEDED(opt_insp.As(&render_opts))) {
                    render_opts->put_DestinationWidth(dst_w);
                    render_opts->put_DestinationHeight(dst_h);
                    ABI::Windows::UI::Color bg{};
                    if (options.transparent_background) {
                        bg = {0, 0, 0, 0};
                    } else {
                        bg = {255, 255, 255, 255};
                    }
                    render_opts->put_BackgroundColor(bg);

                    ComPtr<WF::IAsyncAction> render_action;
                    HRESULT hr = page->RenderWithOptionsToStreamAsync(
                        out_stream.Get(), render_opts.Get(), &render_action);
                    if (SUCCEEDED(hr) && SUCCEEDED(WaitAction(render_action.Get()))) {
                        UINT64 stream_size = 0;
                        if (SUCCEEDED(out_stream->get_Size(&stream_size)) && stream_size > 0 &&
                            stream_size < (64ULL << 20)) {
                            ComPtr<WSS::IInputStream> in_str;
                            ComPtr<WSS::IDataReaderFactory> reader_factory;
                            ComPtr<WSS::IDataReader> reader;
                            if (SUCCEEDED(out_stream->GetInputStreamAt(0, &in_str)) &&
                                SUCCEEDED(RoGetActivationFactory(
                                    HStringReference(RuntimeClass_Windows_Storage_Streams_DataReader)
                                        .Get(),
                                    IID_PPV_ARGS(&reader_factory))) &&
                                SUCCEEDED(reader_factory->CreateDataReader(in_str.Get(), &reader))) {
                                ComPtr<WF::IAsyncOperation<UINT32>> load_op;
                                UINT32 loaded = 0;
                                HRESULT load_hr = reader->LoadAsync(
                                    static_cast<UINT32>(stream_size), &load_op);
                                if (SUCCEEDED(load_hr)) {
                                    load_hr = WaitOperation<
                                        UINT32, WF::IAsyncOperation<UINT32>,
                                        WF::IAsyncOperationCompletedHandler<UINT32>>(load_op.Get(),
                                                                                     &loaded);
                                }
                                if (SUCCEEDED(load_hr) && loaded > 0) {
                                    PdfRenderedPage result;
                                    result.width = static_cast<int>(dst_w);
                                    result.height = static_cast<int>(dst_h);
                                    result.encoded_image.resize(loaded);
                                    if (SUCCEEDED(reader->ReadBytes(loaded,
                                                                    result.encoded_image.data()))) {
                                        return result;
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    return pdf_fallback::RenderPage(path, page_index);
}

} // namespace den::pal
