// SPDX-License-Identifier: Apache-2.0

/**
 * @file      Hdf5DimensionScales.hpp
 * @brief     NetCDF-4 dimension names for HDF5 datasets, written with the core HDF5 API.
 *
 * NetCDF-4 reads a dimension from an HDF5 dimension scale: CLASS and NAME on the scale,
 * DIMENSION_LIST on each dataset that uses it and REFERENCE_LIST back on the scale. These
 * helpers write that layout without the high-level library, which the browser build lacks.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#pragma once
#include "Hdf5ObjectCreation.hpp"

#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <map>
#include <string>
#include <vector>

namespace openswmm::io {
/// What netCDF-C writes as NAME on a dimension that has no coordinate variable.
inline constexpr const char* kNetcdfDimensionOnly =
    "This is a netCDF dimension but not a netCDF variable.";

/**
 * @brief Write a scalar NUL-terminated string attribute, sized as the dimension-scale library
 * sizes CLASS and NAME.
 * @param[in] loc Borrowed open object; the attribute must not exist yet.
 * @param[in] name Attribute name (CLASS or NAME).
 * @param[in] value NUL-terminated string the attribute holds.
 * @return The write status, negative on any failure.
 */
inline herr_t writeScaleAttribute(hid_t loc, const char* name, const char* value) {
    const hid_t type = H5Tcopy(H5T_C_S1);
    H5Tset_size(type, std::strlen(value) + 1);
    H5Tset_strpad(type, H5T_STR_NULLTERM);
    const hid_t space = H5Screate(H5S_SCALAR);
    const hid_t attr = H5Acreate2(loc, name, type, space, H5P_DEFAULT, H5P_DEFAULT);
    const herr_t status = attr >= 0 ? H5Awrite(attr, type, value) : -1;
    if (attr >= 0)
        H5Aclose(attr);
    H5Sclose(space);
    H5Tclose(type);
    return status;
}

/**
 * @brief Name each axis of a dataset after a dimension scale linked in `scales`.
 *
 * A missing scale is created as netCDF-C creates a dimension without a variable: an unwritten
 * big-endian float dataset of the axis length, which takes no storage. An existing scale is
 * used as it is; its length is the caller's to keep equal to the axis.
 *
 * @param[in] scales Borrowed file or group holding the scales; a dimension is visible to that
 * group and the groups below it.
 * @param[in] dataset Borrowed open dataset of rank dims.size(), without a DIMENSION_LIST yet.
 * @param[in] dims Scale names, outermost axis first.
 * @return 0, or negative if any step failed (the dataset may then be partly labeled).
 */
inline herr_t attachNetcdfDimensions(hid_t scales, hid_t dataset,
                                     std::initializer_list<const char*> dims) {
    std::vector<hsize_t> extent(dims.size());
    const hid_t space = H5Dget_space(dataset);
    const bool ranked = space >= 0 &&
                        H5Sget_simple_extent_ndims(space) == static_cast<int>(dims.size()) &&
                        H5Sget_simple_extent_dims(space, extent.data(), nullptr) >= 0;
    if (space >= 0)
        H5Sclose(space);
    if (!ranked)
        return -1;
    herr_t status = 0;
    std::vector<hobj_ref_t> refs(dims.size());
    std::vector<hvl_t> list(dims.size());
    std::size_t axis = 0;
    for (const char* name : dims) {
        if (H5Lexists(scales, name, H5P_DEFAULT) <= 0) {
            hsize_t n = extent[axis];
            const hid_t scale_space = H5Screate_simple(1, &n, nullptr);
            const hid_t scale = createHdf5Dataset(scales, name, H5T_IEEE_F32BE, scale_space,
                                                  H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
            char label[96];
            std::snprintf(label, sizeof label, "%s%10d", kNetcdfDimensionOnly, static_cast<int>(n));
            if (scale < 0 || writeScaleAttribute(scale, "CLASS", "DIMENSION_SCALE") < 0 ||
                writeScaleAttribute(scale, "NAME", label) < 0)
                status = -1;
            if (scale >= 0)
                H5Dclose(scale);
            H5Sclose(scale_space);
        }
        if (H5Rcreate(&refs[axis], scales, name, H5R_OBJECT, -1) < 0)
            status = -1;
        list[axis] = {1, &refs[axis]};
        ++axis;
    }
    hsize_t rank = dims.size();
    const hid_t type = H5Tvlen_create(H5T_STD_REF_OBJ);
    const hid_t list_space = H5Screate_simple(1, &rank, nullptr);
    const hid_t attr =
        H5Acreate2(dataset, "DIMENSION_LIST", type, list_space, H5P_DEFAULT, H5P_DEFAULT);
    if (attr < 0 || H5Awrite(attr, type, list.data()) < 0)
        status = -1;
    if (attr >= 0)
        H5Aclose(attr);
    H5Sclose(list_space);
    H5Tclose(type);
    return status;
}

namespace detail {
/// One REFERENCE_LIST entry, laid out as HDF5's dimension-scale library writes it.
struct ScaleReference {
    hobj_ref_t dataset;
    unsigned int dimension;
};
/**
 * @brief Gather, per scale path, the (dataset, axis) pairs that name it.
 * @param[in] group Borrowed group whose linked datasets are read.
 * @param[in] descend Also read the datasets of its child groups (one level).
 * @param[in,out] back Scale path → references, appended to.
 * @param[in,out] status Set negative on any failure.
 */
inline void collectScaleReferences(hid_t group, bool descend,
                                   std::map<std::string, std::vector<ScaleReference>>& back,
                                   herr_t& status) {
    H5G_info_t info{};
    if (H5Gget_info(group, &info) < 0) {
        status = -1;
        return;
    }
    const hid_t vlen = H5Tvlen_create(H5T_STD_REF_OBJ);
    for (hsize_t i = 0; i < info.nlinks; ++i) {
        char name[256];
        const auto length = H5Lget_name_by_idx(group, ".", H5_INDEX_NAME, H5_ITER_INC, i, name,
                                               sizeof name, H5P_DEFAULT);
        if (length <= 0 || length >= static_cast<ssize_t>(sizeof name))
            continue;
        if (descend) {
            H5L_info_t link{};
            if (H5Lget_info(group, name, &link, H5P_DEFAULT) >= 0 && link.type == H5L_TYPE_HARD) {
                const hid_t child = H5Oopen(group, name, H5P_DEFAULT);
                if (child >= 0 && H5Iget_type(child) == H5I_GROUP)
                    collectScaleReferences(child, false, back, status);
                if (child >= 0)
                    H5Oclose(child);
            }
        }
        if (H5Aexists_by_name(group, name, "DIMENSION_LIST", H5P_DEFAULT) <= 0)
            continue;
        const hid_t attr = H5Aopen_by_name(group, name, "DIMENSION_LIST", H5P_DEFAULT, H5P_DEFAULT);
        const hid_t space = H5Aget_space(attr);
        std::vector<hvl_t> list(static_cast<std::size_t>(H5Sget_simple_extent_npoints(space)));
        hobj_ref_t self{};
        const herr_t read = H5Aread(attr, vlen, list.data());
        if (read < 0 || H5Rcreate(&self, group, name, H5R_OBJECT, -1) < 0)
            status = -1;
        for (std::size_t axis = 0; read >= 0 && axis < list.size(); ++axis)
            for (std::size_t j = 0; j < list[axis].len; ++j) {
                char scale[256];
                const auto n =
                    H5Rget_name(group, H5R_OBJECT, static_cast<hobj_ref_t*>(list[axis].p) + j,
                                scale, sizeof scale);
                if (n > 0 && n < static_cast<ssize_t>(sizeof scale))
                    back[scale].push_back({self, static_cast<unsigned int>(axis)});
                else
                    status = -1;
            }
        if (read >= 0)
            H5Dvlen_reclaim(vlen, space, H5P_DEFAULT, list.data());
        H5Sclose(space);
        H5Aclose(attr);
    }
    H5Tclose(vlen);
}
}

/**
 * @brief Write each scale's REFERENCE_LIST from the DIMENSION_LIST of the datasets that use it.
 *
 * Call once, after the last dataset of the group has its dimensions: each scale gets one new
 * attribute, and a scale that already has one fails.
 *
 * @param[in] group Borrowed file or group whose datasets are read.
 * @param[in] descend Also read the datasets of its child groups (one level).
 * @return 0, or negative if any step failed.
 */
inline herr_t writeNetcdfDimensionReferences(hid_t group, bool descend) {
    herr_t status = 0;
    std::map<std::string, std::vector<detail::ScaleReference>> back;
    detail::collectScaleReferences(group, descend, back, status);
    const hid_t entry = H5Tcreate(H5T_COMPOUND, sizeof(detail::ScaleReference));
    H5Tinsert(entry, "dataset", HOFFSET(detail::ScaleReference, dataset), H5T_STD_REF_OBJ);
    H5Tinsert(entry, "dimension", HOFFSET(detail::ScaleReference, dimension), H5T_NATIVE_UINT);
    for (const auto& [scale, refs] : back) {
        // H5Rget_name gives an absolute path, which opens from any object in the file.
        const hid_t ds = H5Dopen2(group, scale.c_str(), H5P_DEFAULT);
        hsize_t n = refs.size();
        const hid_t space = H5Screate_simple(1, &n, nullptr);
        const hid_t attr =
            ds >= 0 ? H5Acreate2(ds, "REFERENCE_LIST", entry, space, H5P_DEFAULT, H5P_DEFAULT) : -1;
        if (attr < 0 || H5Awrite(attr, entry, refs.data()) < 0)
            status = -1;
        if (attr >= 0)
            H5Aclose(attr);
        H5Sclose(space);
        if (ds >= 0)
            H5Dclose(ds);
    }
    H5Tclose(entry);
    return status;
}
}
