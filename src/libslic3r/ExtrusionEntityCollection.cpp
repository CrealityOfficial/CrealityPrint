#include "ExtrusionEntityCollection.hpp"
#include "ShortestPath.hpp"
#include "Exception.hpp"
#include <algorithm>
#include <cmath>
#include <map>

namespace Slic3r {

void filter_by_extrusion_role_in_place(ExtrusionEntitiesPtr &extrusion_entities, ExtrusionRole role)
{
	if (role != erMixed) {
		auto first  = extrusion_entities.begin();
		auto last   = extrusion_entities.end();
        extrusion_entities.erase(
            std::remove_if(first, last, [&role](const ExtrusionEntity* ee) {
                if ((ee->role() == erSupportTransition && role == erSupportMaterial))
                    return false;
                return ee->role() != role; }),
            last);
	}
}

ExtrusionEntityCollection::ExtrusionEntityCollection(const ExtrusionPaths &paths)
    : no_sort(false), texture_mapping_extruder_override(-1)
{
    this->append(paths);
}

ExtrusionEntityCollection& ExtrusionEntityCollection::operator=(const ExtrusionEntityCollection &other)
{
    if (this == &other)
        return *this;
    clear();
    this->entities      = other.entities;
    for (size_t i = 0; i < this->entities.size(); ++i)
        this->entities[i] = this->entities[i]->clone();
    this->no_sort       = other.no_sort;
    if (other.m_support_flush_sources.size() == other.entities.size())
        m_support_flush_sources = other.m_support_flush_sources;
    this->texture_mapping_extruder_override = other.texture_mapping_extruder_override;
    return *this;
}

void ExtrusionEntityCollection::swap(ExtrusionEntityCollection &c)
{
    std::swap(this->entities, c.entities);
    std::swap(this->no_sort, c.no_sort);
    std::swap(this->m_support_flush_sources, c.m_support_flush_sources);
    std::swap(this->texture_mapping_extruder_override, c.texture_mapping_extruder_override);
}

void ExtrusionEntityCollection::clear()
{
	for (size_t i = 0; i < this->entities.size(); ++i)
		delete this->entities[i];
    this->entities.clear();
    this->m_support_flush_sources.clear();
    this->texture_mapping_extruder_override = -1;
}

bool ExtrusionEntityCollection::has_support_flush_source(SupportFlushPathSource source) const noexcept
{
    if (m_support_flush_sources.size() != entities.size())
        return source == SupportFlushPathSource::Unknown && !entities.empty();
    return std::find(m_support_flush_sources.begin(), m_support_flush_sources.end(), source) != m_support_flush_sources.end();
}

void ExtrusionEntityCollection::set_support_flush_source(size_t first, size_t last, SupportFlushPathSource source)
{
    assert(first <= last && last <= entities.size());
    if (first == last || (source == SupportFlushPathSource::Unknown && m_support_flush_sources.empty()))
        return;
    if (m_support_flush_sources.size() != entities.size())
        m_support_flush_sources.assign(entities.size(), SupportFlushPathSource::Unknown);
    std::fill(m_support_flush_sources.begin() + first, m_support_flush_sources.begin() + last, source);
}

void ExtrusionEntityCollection::append(ExtrusionEntitiesPtr &&src, const std::vector<SupportFlushPathSource> &sources)
{
    const size_t first = entities.size();
    const size_t count = src.size();
    this->append(std::move(src));
    // A partial sidecar cannot prove which child owns a tag.
    if (count == 0 || sources.size() != count ||
        (m_support_flush_sources.empty() && std::all_of(sources.begin(), sources.end(), [](SupportFlushPathSource source) {
            return source == SupportFlushPathSource::Unknown;
        })))
        return;
    if (m_support_flush_sources.size() != entities.size())
        m_support_flush_sources.assign(entities.size(), SupportFlushPathSource::Unknown);
    std::copy(sources.begin(), sources.end(), m_support_flush_sources.begin() + first);
}

ExtrusionEntityCollection::operator ExtrusionPaths() const
{
    ExtrusionPaths paths;
    for (const ExtrusionEntity *ptr : this->entities) {
        if (const ExtrusionPath *path = dynamic_cast<const ExtrusionPath*>(ptr))
            paths.push_back(*path);
    }
    return paths;
}

ExtrusionEntity *ExtrusionEntityCollection::clone() const
{
    return new ExtrusionEntityCollection(*this);
}

void ExtrusionEntityCollection::reverse()
{
    prepare_support_flush_sources();
    for (ExtrusionEntity *ptr : this->entities)
        // Don't reverse it if it's a loop, as it doesn't change anything in terms of elements ordering
        // and caller might rely on winding order
        if (! ptr->is_loop())
        	ptr->reverse();
    std::reverse(this->entities.begin(), this->entities.end());
    std::reverse(this->m_support_flush_sources.begin(), this->m_support_flush_sources.end());
}

void ExtrusionEntityCollection::replace(size_t i, const ExtrusionEntity &entity)
{
    prepare_support_flush_sources();
    delete this->entities[i];
    this->entities[i] = entity.clone();
    // A replacement does not inherit the deleted entity's proven generation source.
    if (!m_support_flush_sources.empty())
        m_support_flush_sources[i] = SupportFlushPathSource::Unknown;
}

void ExtrusionEntityCollection::remove(size_t i)
{
    prepare_support_flush_sources();
    delete this->entities[i];
    this->entities.erase(this->entities.begin() + i);
    if (!m_support_flush_sources.empty())
        m_support_flush_sources.erase(m_support_flush_sources.begin() + i);
}

ExtrusionEntityCollection ExtrusionEntityCollection::chained_path_from(const ExtrusionEntitiesPtr& extrusion_entities, const Point &start_near, ExtrusionRole role)
{
	// Return a filtered copy of the collection.
    ExtrusionEntityCollection out;
    out.entities = filter_by_extrusion_role(extrusion_entities, role);
	// Clone the extrusion entities.
	for (auto &ptr : out.entities)
		ptr = ptr->clone();
	chain_and_reorder_extrusion_entities(out.entities, &start_near);
    return out;
}

ExtrusionEntityCollection ExtrusionEntityCollection::chained_path_from(const Point &start_near, ExtrusionRole role) const
{
    if (this->no_sort)
        return *this;
    ExtrusionEntityCollection out;
    std::map<const ExtrusionEntity*, SupportFlushPathSource> sources;
    for (size_t i = 0; i < entities.size(); ++i) {
        const ExtrusionRole child_role = entities[i]->role();
        if (role != erMixed && child_role != role && !(child_role == erSupportTransition && role == erSupportMaterial))
            continue;
        out.append(*entities[i]);
        if (!m_support_flush_sources.empty())
            sources.emplace(out.entities.back(), support_flush_source(i));
    }
    chain_and_reorder_extrusion_entities(out.entities, &start_near);
    if (!sources.empty()) {
        out.m_support_flush_sources.reserve(out.entities.size());
        for (const ExtrusionEntity *entity : out.entities)
            out.m_support_flush_sources.push_back(sources.at(entity));
    }
    return out;
}

void ExtrusionEntityCollection::polygons_covered_by_width(Polygons &out, const float scaled_epsilon) const
{
    for (const ExtrusionEntity *entity : this->entities)
        entity->polygons_covered_by_width(out, scaled_epsilon);
}

void ExtrusionEntityCollection::polygons_covered_by_spacing(Polygons &out, const float scaled_epsilon) const
{
    for (const ExtrusionEntity *entity : this->entities)
        entity->polygons_covered_by_spacing(out, scaled_epsilon);
}

// Recursively count paths and loops contained in this collection.
size_t ExtrusionEntityCollection::items_count() const
{
    size_t count = 0;
    for (const ExtrusionEntity *entity : this->entities)
        if (entity->is_collection())
            count += static_cast<const ExtrusionEntityCollection*>(entity)->items_count();
        else
            ++ count;
    return count;
}

// Returns a single vector of pointers to all non-collection items contained in this one.
ExtrusionEntityCollection ExtrusionEntityCollection::flatten(bool preserve_ordering) const
{
	struct Flatten {
		Flatten(bool preserve_ordering) : preserve_ordering(preserve_ordering) {}
		ExtrusionEntityCollection out;
		bool   					  preserve_ordering;
		void recursive_do(const ExtrusionEntityCollection &collection, SupportFlushPathSource inherited = SupportFlushPathSource::Unknown) {
		    if (collection.no_sort && preserve_ordering) {
		    	// Don't flatten whatever happens below this level.
                out.append(collection, inherited);
		    } else {
                for (size_t i = 0; i < collection.entities.size(); ++i) {
                    const ExtrusionEntity *entity = collection.entities[i];
                    const SupportFlushPathSource own = collection.support_flush_source(i);
                    const SupportFlushPathSource source = inherited == SupportFlushPathSource::Unknown ? own :
                        (own == SupportFlushPathSource::Unknown || own == inherited ? inherited : SupportFlushPathSource::Mixed);
                    if (entity->is_collection())
                        this->recursive_do(*static_cast<const ExtrusionEntityCollection*>(entity), source);
                    else
                        out.append(*entity, source);
                }
			}
		}
	} flatten(preserve_ordering);

	flatten.recursive_do(*this);
    return flatten.out;
}

double ExtrusionEntityCollection::min_mm3_per_mm() const
{
    double min_mm3_per_mm = std::numeric_limits<double>::max();
    for (const ExtrusionEntity *entity : this->entities)
    	min_mm3_per_mm = std::min(min_mm3_per_mm, entity->min_mm3_per_mm());
    return min_mm3_per_mm;
}

// Following methods shall never be called on an ExtrusionEntityCollection.
Polyline ExtrusionEntityCollection::as_polyline() const {
    throw Slic3r::RuntimeError("Calling as_polyline() on a ExtrusionEntityCollection");
    return Polyline();
};

double ExtrusionEntityCollection::length() const {
    throw Slic3r::RuntimeError("Calling length() on a ExtrusionEntityCollection");
    return 0.;        
}

}
