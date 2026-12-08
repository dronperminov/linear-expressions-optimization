#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace leo {

class TernaryVector {
    std::vector<uint64_t> digits;
    std::vector<uint64_t> signs;
    size_t dimension;
    bool valid;
public:
    TernaryVector(const std::vector<int>& values);
    TernaryVector(size_t dimension);
    TernaryVector(size_t dimension, size_t index);

    TernaryVector operator+(const TernaryVector& vector) const;
    TernaryVector operator-(const TernaryVector& vector) const;
    TernaryVector operator-() const;
    TernaryVector operator*(int scale) const;

    TernaryVector& operator+=(const TernaryVector& vector);
    TernaryVector& operator-=(const TernaryVector& vector);
    TernaryVector& operator*=(int scale);

    TernaryVector getCanonized() const;
    TernaryVector addScaled(const TernaryVector& vector, int scale) const;

    int operator[](size_t index) const;
    size_t getHash() const;

    bool operator==(const TernaryVector& vector) const;
    bool operator!=(const TernaryVector& vector) const;
    bool operator<(const TernaryVector& vector) const;
    int compare(const TernaryVector& vector) const; 

    size_t getDimension() const;
    size_t getSupport() const;
    int getMaxAbs() const;
    size_t getDistance(const TernaryVector& vector) const;
    size_t getHammingDistance(const TernaryVector& vector) const;
    size_t getMatchesCount(const TernaryVector& vector) const;
    std::vector<size_t> getNonZeroIndices() const;
    size_t getNonZeroIndex() const;
    uint64_t getFingerprint() const;

    bool isValid() const;
    bool isZero() const;
    bool isOneHot() const;
    bool isSubVector(const TernaryVector& vector) const;

    void set(size_t index, int value);
    int get(size_t index) const;

    void canonize();
private:
    uint64_t mix(uint64_t x) const;
};

} // namespace leo

namespace std {
    template <>
    struct hash<leo::TernaryVector> {
        size_t operator()(const leo::TernaryVector& vector) const {
            return vector.getHash();
        }
    };
}
