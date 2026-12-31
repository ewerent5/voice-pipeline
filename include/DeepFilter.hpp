// =============================================================================
//  DeepFilter.h — динамический загрузчик C-API DeepFilterNet (df.dll)
//  Сигнатуры взяты 1:1 из libDF/src/capi.rs (Rikorose/DeepFilterNet).
//
//  ОБЯЗАТЕЛЬНО перед использованием:
//   1) df.dll должна быть собрана С ФИЧЕЙ capi:
//          cd DeepFilterNet/libDF
//          cargo build --release --features capi
//      Проверка экспортов (Developer Command Prompt for VS):
//          dumpbin /exports df.dll | findstr df_
//      -> должны появиться df_create, df_process_frame, df_free и т.д.
//   2) Нужен файл модели .tar.gz, например DeepFilterNet3_onnx.tar.gz
//      (лежит в репозитории: DeepFilterNet/models/DeepFilterNet3_onnx.tar.gz).
//      Это именно ФАЙЛ .tar.gz, а не распакованная папка.
//   3) DeepFilterNet работает с float в диапазоне [-1.0, 1.0]  (НЕ ×32768, как RNNoise!).
//   4) Частота 48 кГц, размер кадра = df_get_frame_length() (обычно 480 семплов = 10 мс).
// =============================================================================
#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <string>
#include <vector>
#include <stdexcept>
#include <cstddef>
#include <algorithm>

// Непрозрачный тип состояния — нам не нужен его layout, только указатель.
struct DFState;

class DeepFilter {
public:
    // Типы функций — РОВНО как объявлено в capi.rs:
    //   df_create(const char* path, float atten_lim, const char* log_level) -> DFState*
    //   df_get_frame_length(DFState*)                 -> size_t
    //   df_set_atten_lim(DFState*, float lim_db)       -> void
    //   df_set_post_filter_beta(DFState*, float beta)  -> void
    //   df_process_frame(DFState*, float* in, float* out) -> float  (возвращает локальный SNR)
    //   df_free(DFState*)                              -> void
    using Fn_create = DFState * (*)(const char*, float, const char*);
    using Fn_frame_len = size_t(*)(DFState*);
    using Fn_set_atten = void     (*)(DFState*, float);
    using Fn_set_pf_beta = void     (*)(DFState*, float);
    using Fn_process = float    (*)(DFState*, float*, float*);
    using Fn_free = void     (*)(DFState*);

    // dll_path     — путь к df.dll (например "df.dll", если лежит рядом с .exe).
    // model_path   — путь к .tar.gz модели (НЕ к папке!).
    // atten_lim_db — лимит подавления в дБ: 100 = максимум (без ограничения),
    //                меньше = мягче (оставляет часть естественного фона), 0 ≈ выключить.
    DeepFilter(const std::string& dll_path,
        const std::string& model_path,
        float atten_lim_db = 100.0f)
    {
        // --- 1. Грузим DLL ------------------------------------------------
        dll_ = LoadLibraryA(dll_path.c_str());
        if (!dll_)
            throw std::runtime_error(
                "Не удалось загрузить '" + dll_path + "' (GetLastError=" +
                std::to_string(GetLastError()) + "). Проверь, что файл лежит рядом с .exe.");

        // --- 2. Достаём функции по ПРАВИЛЬНЫМ именам ----------------------
        create_ = resolve<Fn_create>("df_create");
        frame_len_fn_ = resolve<Fn_frame_len>("df_get_frame_length");
        set_atten_ = resolve<Fn_set_atten>("df_set_atten_lim");
        set_pf_ = resolve<Fn_set_pf_beta>("df_set_post_filter_beta");
        process_ = resolve<Fn_process>("df_process_frame");
        free_ = resolve<Fn_free>("df_free");

        // --- 3. КРИТИЧНО: проверяем существование модели ДО df_create -----
        // При неверном пути Rust внутри делает panic и АВАРИЙНО ЗАВЕРШАЕТ
        // процесс (а не возвращает nullptr!), потому что паника не должна
        // пересекать границу FFI. Поэтому файл проверяем сами.
        if (GetFileAttributesA(model_path.c_str()) == INVALID_FILE_ATTRIBUTES)
            throw std::runtime_error(
                "Файл модели не найден: '" + model_path +
                "'. Нужен путь к .tar.gz (например DeepFilterNet3_onnx.tar.gz из "
                "DeepFilterNet/models/). С неверным путём df.dll уронит весь процесс!");

        // --- 4. Создаём состояние нейросети -------------------------------
        // log_level = nullptr -> без логгера. Если хочешь логи, передай валидный
        // уровень: "error"/"warn"/"info"/"debug"/"trace" (иначе тоже panic),
        // и НЕ создавай DeepFilter дважды с логом (логгер инициализируется глобально).
        state_ = create_(model_path.c_str(), atten_lim_db, nullptr);
        if (!state_)
            throw std::runtime_error("df_create вернул nullptr.");

        frame_len_ = frame_len_fn_(state_);   // обычно 480 при 48 кГц
        scratch_.resize(frame_len_);
    }

    ~DeepFilter() {
        if (state_ && free_) free_(state_);
        if (dll_) FreeLibrary(dll_);
    }

    DeepFilter(const DeepFilter&) = delete;  // владеем сырым DFState* и HMODULE
    DeepFilter& operator=(const DeepFilter&) = delete;

    // Размер кадра в семплах. Вход/выход ДОЛЖНЫ быть ровно такой длины.
    size_t frame_length() const { return frame_len_; }

    // Обработка из отдельного входного буфера в отдельный выходной.
    // ВАЖНО: in и out должны быть РАЗНЫМИ буферами. Данные — float [-1.0, 1.0].
    // Возвращает локальный SNR текущего кадра.
    float process(const float* in, float* out) {
        // df_process_frame не пишет во вход, но принимает его как float* (не const).
        return process_(state_, const_cast<float*>(in), out);
    }

    // Безопасная обработка "на месте": io переписывается результатом.
    // Внутри используется отдельный буфер, чтобы не нарушать требование
    // "вход != выход". Удобно для интеграции в существующий код с одним буфером.
    float processInPlace(float* io) {
        std::copy(io, io + frame_len_, scratch_.begin());
        return process_(state_, scratch_.data(), io);
    }

    // Лимит подавления в дБ (можно менять на лету).
    void setAttenLimit(float db) { set_atten_(state_, db); }

    // Пост-фильтр: 0 = выкл; разумный диапазон 0.02–0.05 (чуть агрессивнее
    // давит остаточный шум ценой лёгкого искажения). По умолчанию 0.
    void setPostFilterBeta(float beta) { set_pf_(state_, beta); }

private:
    template <typename T>
    T resolve(const char* name) {
        auto fn = reinterpret_cast<T>(GetProcAddress(dll_, name));
        if (!fn)
            throw std::runtime_error(
                std::string("В df.dll нет функции '") + name +
                "'. Почти наверняка DLL собрана БЕЗ --features capi. "
                "Проверь: dumpbin /exports df.dll | findstr df_");
        return fn;
    }

    HMODULE  dll_ = nullptr;
    DFState* state_ = nullptr;
    size_t   frame_len_ = 0;
    std::vector<float> scratch_;

    Fn_create      create_ = nullptr;
    Fn_frame_len   frame_len_fn_ = nullptr;
    Fn_set_atten   set_atten_ = nullptr;
    Fn_set_pf_beta set_pf_ = nullptr;
    Fn_process     process_ = nullptr;
    Fn_free        free_ = nullptr;
};
