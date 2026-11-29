#include "vec/vector/column_vector.hpp"

#include <cstring>
#include <stdexcept>

namespace vec::vector {

ColumnVector::ColumnVector(DataType type, size_t capacity, std::pmr::memory_resource* mr)
    : type_(type),
      encoding_(VectorEncoding::kFlat),
      capacity_(capacity),
      mr_(mr ? mr : std::pmr::get_default_resource()),
      buffer_(capacity * DataTypeSize(type), mr_, kCacheLineAlignment),
      validity_(capacity, mr_),
      dict_sel_(capacity, mr_) {}

ColumnVector ColumnVector::MakeConstant(DataType type, const ScalarValue& value, size_t capacity,
                                        std::pmr::memory_resource* mr) {
    ColumnVector vec(type, capacity, mr);
    vec.SetConstant(value);
    return vec;
}

void ColumnVector::EnsureOwnedBuffer(size_t min_elements) {
    external_data_ = nullptr;
    const size_t needed_bytes = min_elements * DataTypeSize(type_);
    if (buffer_.SizeBytes() < needed_bytes) {
        buffer_.Resize(needed_bytes, mr_, kCacheLineAlignment);
    }
}

void ColumnVector::Reset() {
    encoding_ = VectorEncoding::kFlat;
    dict_child_.reset();
    EnsureOwnedBuffer(capacity_);
    validity_.SetAllValid();
}

void ColumnVector::SetConstant(const ScalarValue& value) {
    encoding_ = VectorEncoding::kConstant;
    dict_child_.reset();
    EnsureOwnedBuffer(1);
    if (std::holds_alternative<std::monostate>(value)) {
        validity_.SetInvalid(0);
    } else {
        validity_.SetAllValid();
        WriteFlatElement(0, value);
    }
}

void ColumnVector::Reference(const ColumnVector& other) {
    assert(type_ == other.type_);
    encoding_ = other.encoding_;
    capacity_ = other.capacity_;
    validity_ = other.validity_;
    if (other.encoding_ == VectorEncoding::kDictionary) {
        dict_child_ = other.dict_child_;
        dict_sel_ = other.dict_sel_;
        external_data_ = nullptr;
    } else {
        dict_child_.reset();
        external_data_ = other.RawData();
    }
}

void ColumnVector::Slice(const std::shared_ptr<const ColumnVector>& source,
                         const SelectionVector& sel, size_t sel_count) {
    assert(source != nullptr);
    assert(type_ == source->type_);
    assert(sel_count <= capacity_);

    if (source->encoding_ == VectorEncoding::kConstant) {
        encoding_ = VectorEncoding::kConstant;
        dict_child_.reset();
        EnsureOwnedBuffer(1);
        if (!source->IsValid(0)) {
            validity_.SetInvalid(0);
        } else {
            validity_.SetAllValid();
            std::memcpy(buffer_.Data(), source->RawData(), DataTypeSize(type_));
        }
        return;
    }

    encoding_ = VectorEncoding::kDictionary;
    external_data_ = nullptr;
    validity_.SetAllValid();

    if (source->encoding_ == VectorEncoding::kDictionary) {
        dict_child_ = source->dict_child_;
        uint16_t* dst_sel = dict_sel_.MutableData();
        const uint16_t* src_dict_sel = source->dict_sel_.Data();
        const uint16_t* in_sel = sel.Data();
        for (size_t i = 0; i < sel_count; ++i) {
            const uint16_t logical_idx = in_sel[i];
            dst_sel[i] = src_dict_sel[logical_idx];
            if (!source->IsValid(logical_idx)) {
                validity_.SetInvalid(i);
            }
        }
    } else {
        dict_child_ = source;
        uint16_t* dst_sel = dict_sel_.MutableData();
        const uint16_t* in_sel = sel.Data();
        for (size_t i = 0; i < sel_count; ++i) {
            const uint16_t idx = in_sel[i];
            dst_sel[i] = idx;
            if (!source->IsValid(idx)) {
                validity_.SetInvalid(i);
            }
        }
    }
    dict_sel_.SetCount(sel_count);
}

bool ColumnVector::IsValid(size_t row) const noexcept {
    switch (encoding_) {
        case VectorEncoding::kFlat:
            return validity_.IsValid(row);
        case VectorEncoding::kConstant:
            return validity_.IsValid(0);
        case VectorEncoding::kDictionary:
            return validity_.IsValid(row) && dict_child_->IsValid(dict_sel_[row]);
    }
    return false;
}

ScalarValue ColumnVector::ReadFlatElement(size_t physical_idx) const {
    const std::byte* raw = RawData();
    switch (type_) {
        case DataType::kInt64:
            return reinterpret_cast<const int64_t*>(raw)[physical_idx];
        case DataType::kFloat64:
            return reinterpret_cast<const double*>(raw)[physical_idx];
        case DataType::kBool:
            return reinterpret_cast<const uint8_t*>(raw)[physical_idx] != 0;
        case DataType::kString:
            return reinterpret_cast<const StringView*>(raw)[physical_idx];
    }
    return std::monostate{};
}

void ColumnVector::WriteFlatElement(size_t physical_idx, const ScalarValue& value) {
    std::byte* raw = MutableRawData();
    switch (type_) {
        case DataType::kInt64:
            reinterpret_cast<int64_t*>(raw)[physical_idx] = std::get<int64_t>(value);
            break;
        case DataType::kFloat64:
            reinterpret_cast<double*>(raw)[physical_idx] = std::get<double>(value);
            break;
        case DataType::kBool:
            reinterpret_cast<uint8_t*>(raw)[physical_idx] = std::get<bool>(value) ? 1 : 0;
            break;
        case DataType::kString:
            reinterpret_cast<StringView*>(raw)[physical_idx] = std::get<StringView>(value);
            break;
    }
}

ScalarValue ColumnVector::GetValue(size_t row) const {
    if (!IsValid(row)) {
        return std::monostate{};
    }
    switch (encoding_) {
        case VectorEncoding::kFlat:
            return ReadFlatElement(row);
        case VectorEncoding::kConstant:
            return ReadFlatElement(0);
        case VectorEncoding::kDictionary:
            return dict_child_->ReadFlatElement(dict_sel_[row]);
    }
    return std::monostate{};
}

void ColumnVector::SetValue(size_t row, const ScalarValue& value) {
    assert(encoding_ == VectorEncoding::kFlat || encoding_ == VectorEncoding::kConstant);
    const size_t target = (encoding_ == VectorEncoding::kConstant) ? 0 : row;
    if (std::holds_alternative<std::monostate>(value)) {
        validity_.SetInvalid(target);
    } else {
        validity_.SetValid(target, true);
        WriteFlatElement(target, value);
    }
}

void ColumnVector::Flatten(size_t count) {
    assert(count <= capacity_);
    if (encoding_ == VectorEncoding::kFlat && external_data_ == nullptr) {
        return;
    }

    const size_t elem_size = DataTypeSize(type_);
    AlignedBuffer new_buf(capacity_ * elem_size, mr_, kCacheLineAlignment);
    ValidityMask new_validity(capacity_, mr_);

    if (encoding_ == VectorEncoding::kConstant) {
        if (!validity_.IsValid(0)) {
            new_validity.SetAllInvalid();
        } else {
            const std::byte* src = RawData();
            std::byte* dst = new_buf.Data();
            for (size_t i = 0; i < count; ++i) {
                std::memcpy(dst + i * elem_size, src, elem_size);
            }
        }
    } else if (encoding_ == VectorEncoding::kDictionary) {
        const std::byte* src = dict_child_->RawData();
        std::byte* dst = new_buf.Data();
        const uint16_t* sel = dict_sel_.Data();
        for (size_t i = 0; i < count; ++i) {
            if (!IsValid(i)) {
                new_validity.SetInvalid(i);
            } else {
                std::memcpy(dst + i * elem_size, src + static_cast<size_t>(sel[i]) * elem_size,
                            elem_size);
            }
        }
    } else {
        // Non-owning FLAT reference -> materialize into owned buffer
        if (count > 0) {
            std::memcpy(new_buf.Data(), external_data_, count * elem_size);
        }
        new_validity.CopyFrom(validity_, count);
    }

    buffer_ = std::move(new_buf);
    external_data_ = nullptr;
    validity_ = std::move(new_validity);
    dict_child_.reset();
    encoding_ = VectorEncoding::kFlat;
}

void ColumnVector::Compact(const SelectionVector& sel, size_t sel_count) {
    assert(sel_count <= capacity_);
    if (encoding_ == VectorEncoding::kConstant) {
        return;
    }

    const size_t elem_size = DataTypeSize(type_);
    AlignedBuffer new_buf(capacity_ * elem_size, mr_, kCacheLineAlignment);
    ValidityMask new_validity(capacity_, mr_);
    std::byte* dst = new_buf.Data();
    const uint16_t* indices = sel.Data();

    if (encoding_ == VectorEncoding::kDictionary) {
        const std::byte* src = dict_child_->RawData();
        const uint16_t* dsel = dict_sel_.Data();
        for (size_t i = 0; i < sel_count; ++i) {
            const uint16_t row = indices[i];
            if (!IsValid(row)) {
                new_validity.SetInvalid(i);
            } else {
                std::memcpy(dst + i * elem_size,
                            src + static_cast<size_t>(dsel[row]) * elem_size, elem_size);
            }
        }
    } else if (validity_.IsAllValid()) {
        const std::byte* src = RawData();
        switch (elem_size) {
            case 8: {
                const auto* s = reinterpret_cast<const uint64_t*>(src);
                auto* d = reinterpret_cast<uint64_t*>(dst);
                for (size_t i = 0; i < sel_count; ++i) d[i] = s[indices[i]];
                break;
            }
            case 16: {
                const auto* s = reinterpret_cast<const StringView*>(src);
                auto* d = reinterpret_cast<StringView*>(dst);
                for (size_t i = 0; i < sel_count; ++i) d[i] = s[indices[i]];
                break;
            }
            case 1: {
                const auto* s = reinterpret_cast<const uint8_t*>(src);
                auto* d = reinterpret_cast<uint8_t*>(dst);
                for (size_t i = 0; i < sel_count; ++i) d[i] = s[indices[i]];
                break;
            }
            default: {
                for (size_t i = 0; i < sel_count; ++i) {
                    std::memcpy(dst + i * elem_size,
                                src + static_cast<size_t>(indices[i]) * elem_size, elem_size);
                }
                break;
            }
        }
    } else {
        const std::byte* src = RawData();
        for (size_t i = 0; i < sel_count; ++i) {
            const uint16_t row = indices[i];
            if (!validity_.IsValid(row)) {
                new_validity.SetInvalid(i);
            } else {
                std::memcpy(dst + i * elem_size, src + static_cast<size_t>(row) * elem_size,
                            elem_size);
            }
        }
    }

    buffer_ = std::move(new_buf);
    external_data_ = nullptr;
    validity_ = std::move(new_validity);
    dict_child_.reset();
    encoding_ = VectorEncoding::kFlat;
}

void ColumnVector::CopyTo(ColumnVector& dest, const SelectionVector* sel, size_t count) const {
    assert(type_ == dest.type_);
    assert(count <= dest.capacity_);

    dest.Reset();
    const size_t elem_size = DataTypeSize(type_);
    std::byte* dst = dest.MutableRawData();

    if (encoding_ == VectorEncoding::kConstant) {
        if (!validity_.IsValid(0)) {
            dest.validity_.SetAllInvalid();
        } else {
            const std::byte* src = RawData();
            for (size_t i = 0; i < count; ++i) {
                std::memcpy(dst + i * elem_size, src, elem_size);
            }
        }
        return;
    }

    if (encoding_ == VectorEncoding::kDictionary) {
        const std::byte* src = dict_child_->RawData();
        const uint16_t* dsel = dict_sel_.Data();
        for (size_t i = 0; i < count; ++i) {
            const uint16_t logical = sel ? (*sel)[i] : static_cast<uint16_t>(i);
            if (!IsValid(logical)) {
                dest.validity_.SetInvalid(i);
            } else {
                std::memcpy(dst + i * elem_size,
                            src + static_cast<size_t>(dsel[logical]) * elem_size, elem_size);
            }
        }
        return;
    }

    // kFlat
    const std::byte* src = RawData();
    if (sel == nullptr) {
        if (count > 0) {
            std::memcpy(dst, src, count * elem_size);
        }
        dest.validity_.CopyFrom(validity_, count);
    } else {
        const uint16_t* indices = sel->Data();
        for (size_t i = 0; i < count; ++i) {
            const uint16_t row = indices[i];
            if (!validity_.IsValid(row)) {
                dest.validity_.SetInvalid(i);
            } else {
                std::memcpy(dst + i * elem_size, src + static_cast<size_t>(row) * elem_size,
                            elem_size);
            }
        }
    }
}

}  // namespace vec::vector
