#include <qdb/plan/types/date.h>

namespace NQdb {

NQumir::NAst::TTypePtr CommonTemporalType(
    NQumir::NAst::TTypeFactory& types, const NQumir::NAst::TTypePtr& a, const NQumir::NAst::TTypePtr& b)
{
    if (a == b) {
        return a;
    }
    const auto* aDays = DateStorageType(a);
    const auto* bDays = DateStorageType(b);
    if (aDays && bDays) {
        return MakeDateType(types, aDays->BitWidth() >= bDays->BitWidth() ? aDays->Width : bDays->Width);
    }
    if ((aDays || IsTimestampType(a)) && (bDays || IsTimestampType(b))) {
        return MakeTimestampType(types);
    }
    return nullptr;
}

} // namespace NQdb
