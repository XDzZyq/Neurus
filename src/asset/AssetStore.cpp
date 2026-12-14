#include "asset/AssetStore.hpp"

#include <atomic>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <stdexcept>
#include <utility>

namespace neurus
{

AssetStoreState::~AssetStoreState()
{
	if (!transient) return;
	std::error_code error;
	const auto parent = std::filesystem::weakly_canonical(std::filesystem::temp_directory_path(), error);
	if (error || root.parent_path() != parent || root.filename().string().rfind("neurus-assets-", 0) != 0)
		return;
	std::filesystem::remove_all(root, error);
}

AssetStore AssetStore::Open(std::filesystem::path root, bool allowExternalPaths)
{
	if (root.empty()) throw std::invalid_argument("Asset store root is empty");
	std::error_code error;
	root = std::filesystem::weakly_canonical(root, error);
	if (error || !std::filesystem::is_directory(root))
		throw std::runtime_error("Asset store root is unavailable");
	auto state = std::make_shared<AssetStoreState>();
	state->root = std::move(root);
	state->allowExternalPaths = allowExternalPaths;
	return AssetStore(std::move(state));
}

AssetStore AssetStore::ForDocument(std::filesystem::path bundle) const
{
	if (!m_state) throw std::invalid_argument("A document requires a bound asset store");
	auto state = std::make_shared<AssetStoreState>();
	state->root = m_state->root;
	state->allowExternalPaths = m_state->allowExternalPaths;
	state->dependencies = m_state->dependencies;
	state->bundle = std::move(bundle);
	if (m_state->transient || m_state->owner) state->owner = m_state;
	return AssetStore(std::move(state));
}

bool AssetStore::SameDocument(const AssetStore& other) const
{
	return m_state && other.m_state && Root() == other.Root()
		&& m_state->bundle.lexically_normal() == other.m_state->bundle.lexically_normal();
}

AssetStore AssetStore::CreateTransient()
{
	static std::atomic<std::uint64_t> sequence{0};
	const auto parent = std::filesystem::weakly_canonical(std::filesystem::temp_directory_path());
	for (int attempt = 0; attempt < 100; ++attempt)
	{
		const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
		const auto root = parent / ("neurus-assets-" + std::to_string(nonce) + "-" +
		                            std::to_string(sequence.fetch_add(1)));
		if (!std::filesystem::create_directory(root)) continue;
		auto state = std::make_shared<AssetStoreState>();
		state->root = root;
		state->transient = true;
		return AssetStore(std::move(state));
	}
	throw std::runtime_error("Could not create transient asset store");
}

AssetPath AssetStore::Bind(std::string path) const
{
	return m_state ? AssetPath(m_state, std::move(path)) : AssetPath(std::move(path));
}

const std::filesystem::path& AssetStore::Root() const
{
	static const std::filesystem::path empty;
	return m_state ? m_state->root : empty;
}

AssetDependencies AssetStore::Dependencies() const
{
	AssetDependencies snapshot;
	if (!m_state) return snapshot;
	for (const auto& [parent, children] : m_state->dependencies)
	{
		auto& list = snapshot[parent];
		list.assign(children.begin(), children.end());
		std::sort(list.begin(), list.end());
	}
	return snapshot;
}

void AssetStore::RestoreDependencies(const AssetDependencies& dependencies) const
{
	if (!m_state)
	{
		if (!dependencies.empty()) throw std::invalid_argument("Unbound asset store has dependencies");
		return;
	}
	std::unordered_map<std::string, std::unordered_set<std::string>> checked;
	for (const auto& [parent, children] : dependencies)
	{
		if (parent.empty()) throw std::invalid_argument("Asset dependency parent is empty");
		(void)Bind(parent).Resolve();
		auto& checkedChildren = checked[parent];
		for (const auto& child : children)
		{
			if (child.empty()) throw std::invalid_argument("Asset dependency child is empty");
			(void)Bind(child).Resolve();
			checkedChildren.insert(child);
		}
	}
	m_state->dependencies = std::move(checked);
}

} // namespace neurus
