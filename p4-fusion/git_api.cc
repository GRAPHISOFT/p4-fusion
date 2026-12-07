/*
 * Copyright (c) 2022 Salesforce, Inc.
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 * For full license text, see the LICENSE.txt file in the repo root or https://opensource.org/licenses/BSD-3-Clause
 */
#include "git_api.h"

#include <CoreFoundation/CoreFoundation.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <functional>
#include <stdexcept>
#include <strings.h>
#include <tuple>
#include <unordered_map>
#include <sys/wait.h>

#include "git2.h"
#include "git2/sys/repository.h"
#include "minitrace.h"

#include "lfs/lfs_client.h"
#include "utils/std_helpers.h"

namespace
{

static void GetStringAsNFC(const std::string& str, char* buffer, size_t bufferLength)
{
	CFStringRef cfString = CFStringCreateWithCString(NULL, str.c_str(), kCFStringEncodingUTF8);
	CFMutableStringRef cfMutableString = CFStringCreateMutableCopy(NULL, 0, cfString);
	CFStringNormalize(cfMutableString, kCFStringNormalizationFormC);
	CFStringGetCString(cfMutableString, buffer, bufferLength, kCFStringEncodingUTF8);

	CFRelease(cfString);
	CFRelease(cfMutableString);
}

}

#define GIT2(x)                                                                \
	do                                                                         \
	{                                                                          \
		int error = x;                                                         \
		if (error < 0)                                                         \
		{                                                                      \
			const git_error* e = git_error_last();                             \
			ERR("GitAPI: " << error << ":" << e->klass << ": " << e->message); \
			exit(error);                                                       \
		}                                                                      \
	} while (false)

GitAPI::GitAPI(bool fsyncEnable)
{
	git_libgit2_init();

	GIT2(git_libgit2_opts(GIT_OPT_ENABLE_FSYNC_GITDIR, (int)fsyncEnable));

	// Since we trust the hard-drive and operating system, we can skip the verification.
	GIT2(git_libgit2_opts(GIT_OPT_ENABLE_STRICT_HASH_VERIFICATION, (int)0));

	// Global RAM cache: 1gb...
	GIT2(git_libgit2_opts(GIT_OPT_SET_CACHE_MAX_SIZE, (ssize_t)(1024 * 1024 * 1024)));

	// 20Mb for the file name tree cache...
	GIT2(git_libgit2_opts(GIT_OPT_SET_CACHE_OBJECT_LIMIT, GIT_OBJECT_TREE, (size_t)(20 * 1024 * 1024)));

	// 20Mb for commit info cache...
	GIT2(git_libgit2_opts(GIT_OPT_SET_CACHE_OBJECT_LIMIT, GIT_OBJECT_COMMIT, (size_t)(20 * 1024 * 1024)));
}

GitAPI::~GitAPI()
{
	if (m_Repo)
	{
		git_repository_free(m_Repo);
		m_Repo = nullptr;
	}
	git_libgit2_shutdown();
}

std::string GitAPI::GetDepotPathFromLastCommit() const
{
	git_oid oid;
	GIT2(git_reference_name_to_id(&oid, m_Repo, "HEAD"));

	git_commit* headCommit = nullptr;
	GIT2(git_commit_lookup(&headCommit, m_Repo, &oid));

	std::string message = git_commit_message(headCommit);
	size_t depotPathStart = message.find("depot-paths = \"") + 15;
	size_t depotPathEnd = message.find("\": change") - 1;
	std::string repoDepotPath = message.substr(depotPathStart, depotPathEnd - depotPathStart + 1);

	git_commit_free(headCommit);

	return repoDepotPath;
}

void GitAPI::OpenRepository(const std::string& repoPath)
{
	GIT2(git_repository_open(&m_Repo, repoPath.c_str()));
}

bool GitAPI::InitializeRepository(const std::string& srcPath)
{
	git_repository_init_options options = GIT_REPOSITORY_INIT_OPTIONS_INIT;
	options.flags = GIT_REPOSITORY_INIT_MKPATH | GIT_REPOSITORY_INIT_BARE;
	options.initial_head = "main";
	GIT2(git_repository_init_ext(&m_Repo, srcPath.c_str(), &options));
	SUCCESS("Initialized Git repository at " << srcPath);

	return true;
}

bool GitAPI::IsHEADExists()
{
	git_oid oid;
	int errorCode = git_reference_name_to_id(&oid, m_Repo, "HEAD");
	if (errorCode && errorCode != GIT_ENOTFOUND)
	{
		GIT2(errorCode);
	}
	return errorCode == 0;
}

bool GitAPI::IsBranchExists(const std::string& branchName)
{
	if (branchName.empty())
		return false;

	git_oid oid;
	int errorCode = git_reference_name_to_id(&oid, m_Repo, ("refs/heads/" + branchName).c_str());
	if (errorCode && errorCode != GIT_ENOTFOUND)
	{
		GIT2(errorCode);
	}
	return errorCode == 0;
}

void GitAPI::SetActiveBranch(const std::string& branchName)
{
	if (branchName == m_CurrentBranch)
	{
		return;
	}

	int errorCode;
	// Look up the branch.
	git_reference* branch;
	errorCode = git_reference_lookup(&branch, m_Repo, ("refs/heads/" + branchName).c_str());
	if (errorCode != 0 && errorCode != GIT_ENOTFOUND)
	{
		GIT2(errorCode);
	}
	if (errorCode == GIT_ENOTFOUND)
	{
		// Create the branch from the first index.
		git_commit* firstCommit = nullptr;
		GIT2(git_commit_lookup(&firstCommit, m_Repo, &m_FirstCommitOid));
		GIT2(git_branch_create(&branch, m_Repo, branchName.c_str(), firstCommit, 0));
		git_commit_free(firstCommit);
	}

	// Make head point to the branch.
	git_reference* head;
	GIT2(git_reference_symbolic_create(&head, m_Repo, "HEAD", git_reference_name(branch), 1, branchName.c_str()));
	git_reference_free(head);
	git_reference_free(branch);

	// Now update the files in the index to match the content of the commit pointed at by HEAD.
	git_oid oidParentCommit;
	GIT2(git_reference_name_to_id(&oidParentCommit, m_Repo, "HEAD"));

	git_commit* headCommit = nullptr;
	GIT2(git_commit_lookup(&headCommit, m_Repo, &oidParentCommit));

	git_tree* headCommitTree = nullptr;
	GIT2(git_commit_tree(&headCommitTree, headCommit));

	GIT2(git_index_read_tree(m_Index, headCommitTree));

	git_tree_free(headCommitTree);
	git_commit_free(headCommit);

	m_CurrentBranch = branchName;
}

git_oid GitAPI::CreateBlob(const std::vector<char>& data)
{
	git_oid oid;
	GIT2(git_blob_create_from_buffer(&oid, m_Repo, data.data(), data.size()));
	return oid;
}

UniqueGitPathSpec GitAPI::CreatePathSpec(const std::vector<std::string>& patterns)
{
	git_pathspec* pathspec;

	git_strarray strs;
	strs.count = patterns.size();
	strs.strings = new char*[strs.count];
	for (size_t i = 0; i < strs.count; i++)
	{
		strs.strings[i] = strdup(patterns[i].c_str());
	}

	GIT2(git_pathspec_new(&pathspec, &strs));

	for (size_t i = 0; i < strs.count; i++)
	{
		free(strs.strings[i]);
	}
	delete[] strs.strings;

	return { pathspec, &git_pathspec_free };
}

std::string GitAPI::DetectLatestCL()
{
	git_oid oid;
	GIT2(git_reference_name_to_id(&oid, m_Repo, "HEAD"));

	git_commit* headCommit = nullptr;
	GIT2(git_commit_lookup(&headCommit, m_Repo, &oid));

	std::string message = git_commit_message(headCommit);
	// Look for the specific change message generated from the Commit method.
	// Note that extra branching information can be added after it.
	// ": change = " is 11 characters long.
	size_t clStart = message.rfind(": change = ") + 11;
	size_t clEnd = message.find(']', clStart);
	std::string cl(message, clStart, clEnd - clStart);

	git_commit_free(headCommit);

	return cl;
}

std::string GitAPI::ReadFirstCommitGitAttributes() const
{
	git_commit* firstCommit = nullptr;
	GIT2(git_commit_lookup(&firstCommit, m_Repo, &m_FirstCommitOid));

	git_tree* tree = nullptr;
	GIT2(git_commit_tree(&tree, firstCommit));

	std::string contents;
	git_tree_entry* entry = nullptr;
	int errorCode = git_tree_entry_bypath(&entry, tree, ".gitattributes");
	if (errorCode == 0)
	{
		git_blob* blob = nullptr;
		GIT2(git_blob_lookup(&blob, m_Repo, git_tree_entry_id(entry)));
		contents.assign((const char*)git_blob_rawcontent(blob), (size_t)git_blob_rawsize(blob));
		git_blob_free(blob);
		git_tree_entry_free(entry);
	}
	else if (errorCode != GIT_ENOTFOUND)
	{
		GIT2(errorCode);
	}

	git_tree_free(tree);
	git_commit_free(firstCommit);

	return contents;
}

void GitAPI::CreateIndex(const std::vector<std::string>& gitAttributes, LFSClient* lfsClient)
{
	MTR_SCOPE("Git", __func__);

	// The requested lines come first, followed by the LFS rules if LFS is enabled.
	// The order of the lines matters, as the last matching line wins in .gitattributes.
	std::vector<std::string> gitAttributesLines = gitAttributes;
	if (lfsClient)
	{
		const std::vector<std::string> lfsLines = lfsClient->GetGitAttributesLines();
		gitAttributesLines.insert(gitAttributesLines.end(), lfsLines.begin(), lfsLines.end());
	}
	std::string generatedGitAttributesContent;
	for (const std::string& line : gitAttributesLines)
	{
		generatedGitAttributesContent += line + "\n";
	}

	GIT2(git_repository_index(&m_Index, m_Repo));

	// Directory case handling relies on a case-insensitive index: the same file in a different case replaces the existing entry.
	if ((git_index_caps(m_Index) & GIT_INDEX_CAPABILITY_IGNORE_CASE) == 0)
	{
		ERR("GitAPI: The Git repository must be case-insensitive (core.ignorecase = true), like the Perforce server. Create it on a case-insensitive file system.");
		exit(1);
	}

	if (IsHEADExists())
	{
		git_oid oid_parent_commit = {};
		GIT2(git_reference_name_to_id(&oid_parent_commit, m_Repo, "HEAD"));

		git_commit* head_commit = nullptr;
		GIT2(git_commit_lookup(&head_commit, m_Repo, &oid_parent_commit));

		git_tree* head_commit_tree = nullptr;
		GIT2(git_commit_tree(&head_commit_tree, head_commit));

		GIT2(git_index_read_tree(m_Index, head_commit_tree));

		git_tree_free(head_commit_tree);
		git_commit_free(head_commit);

		// Find the first commit
		git_revwalk* walk;
		git_revwalk_new(&walk, m_Repo);
		git_revwalk_sorting(walk, GIT_SORT_TOPOLOGICAL);
		git_revwalk_push_head(walk);
		git_revwalk_next(&m_FirstCommitOid, walk);
		git_revwalk_free(walk);

		WARN("Loaded index was refreshed to match the tree of the current HEAD commit");

		// Check that the existing repo was initially created with exactly the same .gitattributes content
		const std::string existingGitAttributesContent = ReadFirstCommitGitAttributes();
		if (existingGitAttributesContent != generatedGitAttributesContent)
		{
			ERR("GitAPI: The .gitattributes of the existing repo does not match the one generated from the given --gitAttribute and --lfsSpec options!");
			std::exit(1);
		}
	}
	else
	{
		if (!generatedGitAttributesContent.empty())
		{
			git_index_entry entry = {};
			entry.mode = GIT_FILEMODE_BLOB;
			entry.path = ".gitattributes";
			GIT2(git_index_add_from_buffer(m_Index, &entry, generatedGitAttributesContent.data(), generatedGitAttributesContent.size()));
		}

		// Create initial commit
		git_oid commitTreeID;
		GIT2(git_index_write_tree_to(&commitTreeID, m_Index, m_Repo));

		git_tree* commitTree = nullptr;
		GIT2(git_tree_lookup(&commitTree, m_Repo, &commitTreeID));

		git_signature* author = nullptr;
		GIT2(git_signature_new(&author, "No User", "no@user", 0, 0));

		git_reference* ref = nullptr;
		git_object* parent = nullptr;
		git_revparse_ext(&parent, &ref, m_Repo, "HEAD");

		GIT2(git_commit_create_v(&m_FirstCommitOid, m_Repo, "HEAD", author, author, "UTF-8", "Initial repository.", commitTree, parent ? 1 : 0, parent));

		git_object_free(parent);
		git_reference_free(ref);
		git_signature_free(author);
		git_tree_free(commitTree);

		WARN("No HEAD commit was found. Created fresh index " << git_oid_tostr_s(&m_FirstCommitOid) << ".");
	}
}

void GitAPI::AddFileToIndex(const std::string& relativePath, const std::vector<char>& contents, const bool plusx, const bool canonicalizeDirectoryCase)
{
	MTR_SCOPE("Git", __func__);

	git_index_entry entry = {};
	entry.mode = GIT_FILEMODE_BLOB;
	if (plusx)
	{
		entry.mode = GIT_FILEMODE_BLOB_EXECUTABLE; // 0100755
	}

	// Convert the path to NFC (precomposed form) first. We need to do this because of complexities around decomposed paths
	//   and how they are handled in git. Long story short: on macOS, configuration option core.precomposeUnicode
	//   defaults to true. This makes git "convert" decomposed paths to precomposed paths, when encountered during
	//   filesystem operations. This was probably created to handle the weirdness of the HFS+ filesystem, which
	//   stores file names in decomposed form. However, this setting also implies that there are no decomposed paths
	//   in the repository. If this assumption is broken, it causes issues.
	//
	// As a workaround, we always convert paths to precomposed form, avoiding this issue altogether (and avoiding
	//   mandating setting core.precomposeUnicode to false...). This way, the resulting repo probably won't properly
	//   checkout on HFS+ systems, but that's fine for us, as we use APFS everywhere...
	char pathNFC[GIT_PATH_MAX];
	GetStringAsNFC(relativePath, pathNFC, GIT_PATH_MAX);

	// The Graphisoft Perforce server is case-insensitive, so the same directory may arrive with different casing.
	std::string entryPath = pathNFC;
	if (canonicalizeDirectoryCase)
	{
		const std::string canonicalPath = CanonicalizeDirectoryCase(pathNFC);
		if (canonicalPath != entryPath)
		{
			PRINT_VERBOSE("Directory case canonicalized: " << entryPath << " -> " << canonicalPath);
			entryPath = canonicalPath;
		}
	}
	entry.path = entryPath.c_str();

	GIT2(git_index_add_from_buffer(m_Index, &entry, contents.data(), contents.size()));
}

void GitAPI::RemoveFileFromIndex(const std::string& relativePath)
{
	MTR_SCOPE("Git", __func__);

	// See comment in AddFileToIndex
	char pathNFC[GIT_PATH_MAX];
	GetStringAsNFC(relativePath, pathNFC, GIT_PATH_MAX);

	// Prefer the exact path; fall back to the directory case the file was added with.
	std::string path = pathNFC;
	if (git_index_get_bypath(m_Index, pathNFC, 0) == nullptr)
	{
		path = CanonicalizeDirectoryCase(pathNFC);
		if (path != pathNFC)
		{
			PRINT_VERBOSE("Directory case canonicalized: " << pathNFC << " -> " << path);
		}
	}

	GIT2(git_index_remove_bypath(m_Index, path.c_str()));
}

// With core.ignorecase set, libgit2 sorts the index with strcasecmp instead of byte order.
static bool IsIndexIgnoreCase(git_index* index)
{
	return (git_index_caps(index) & GIT_INDEX_CAPABILITY_IGNORE_CASE) != 0;
}

static int ComparePaths(git_index* index, const char* left, const char* right)
{
	return IsIndexIgnoreCase(index) ? strcasecmp(left, right) : strcmp(left, right);
}

// First index position whose path is not less than 'key', in the sort order of the index.
static size_t IndexLowerBound(git_index* index, const std::string& pathPrefix)
{
	size_t low = 0;
	size_t high = git_index_entrycount(index);
	while (low < high)
	{
		const size_t mid = low + (high - low) / 2;
		if (ComparePaths(index, git_index_get_byindex(index, mid)->path, pathPrefix.c_str()) < 0)
		{
			low = mid + 1;
		}
		else
		{
			high = mid;
		}
	}
	return low;
}

static size_t IndexUpperBoundExclusive(git_index* index, const std::string& pathPrefix)
{
	size_t pos = IndexLowerBound(index, pathPrefix + "0");
	return pos;
}

static bool GetExistingDirectoryName(const char* path, const std::string& prefixPath, std::string& directoryName)
{
	const char* existingChildStartPtr = path + prefixPath.size();
	const char* existingChildEndPtr = strchr(existingChildStartPtr, '/');
	if (existingChildEndPtr == nullptr) // A file directly under the parent, not a directory.
	{
		return false;
	}

	directoryName = std::string(existingChildStartPtr, existingChildEndPtr - existingChildStartPtr);
	return true;
}

bool GitAPI::FindDirectoryIgnoreCase(const std::string& parentPath, const std::string& childName, std::string& existingName)
{
	const size_t count = git_index_entrycount(m_Index);
	const bool ignoreCase = IsIndexIgnoreCase(m_Index);
	const size_t firstParentPrefixIndex = IndexLowerBound(m_Index, parentPath);
	size_t pos = firstParentPrefixIndex;
	while (pos < count)
	{
		const std::string entryPath = git_index_get_byindex(m_Index, pos)->path;
		if (!STDHelpers::StartsWith(entryPath, parentPath, ignoreCase))
		{
			break; // The current entry no longer matches the parent path prefix, so we can stop searching.
		}

		if (ignoreCase && !STDHelpers::StartsWith(entryPath, parentPath))
		{
			pos++; // Case-insensitive index: entry of a parent directory with a different case
			continue;
		}

		std::string existingChildName;
		if (!GetExistingDirectoryName(entryPath.c_str(), parentPath, existingChildName))
		{
			pos++; // Is not a directory
			continue;
		}

		if (STDHelpers::Equals(existingChildName, childName, true))
		{
			existingName = existingChildName;
			return true;
		}

		pos = IndexUpperBoundExclusive(m_Index, parentPath + existingChildName);
	}
	return false;
}

static void EnumeratePathParts(const std::string& relativePath, const std::function<bool(const std::string&, const std::string&)>& callback)
{
	size_t componentStart = 0;
	size_t slash;
	while ((slash = relativePath.find('/', componentStart)) != std::string::npos)
	{
		const std::string parentPath = relativePath.substr(0, componentStart); // With slash at the end
		const std::string childName = relativePath.substr(componentStart, slash - componentStart);
		if (!callback(parentPath, childName))
			break;
		componentStart = slash + 1;
	}
}

std::string GitAPI::CanonicalizeDirectoryCase(const std::string& relativePath)
{
	std::string result = relativePath;

	EnumeratePathParts(relativePath, [&](const std::string& parentPath, const std::string& childName) -> bool
	    {
		const std::string canonicalParent = result.substr(0, parentPath.size());
		std::string existingName;
		if (FindDirectoryIgnoreCase(canonicalParent, childName, existingName))
		{
			size_t replaceStartFrom = parentPath.size(); // parent size with slash
			result.replace(replaceStartFrom, existingName.size(), existingName);
			return true;
		}
		return false; });

	return result;
}

bool GitAPI::IsDirectoryInIndex(const std::string& directoryPath)
{
	const size_t count = git_index_entrycount(m_Index);
	for (size_t pos = IndexLowerBound(m_Index, directoryPath); pos < count; pos++)
	{
		const std::string entryPath = git_index_get_byindex(m_Index, pos)->path;
		if (!STDHelpers::StartsWith(entryPath, directoryPath, true))
		{
			return false;
		}
		if (STDHelpers::StartsWith(entryPath, directoryPath))
		{
			return true;
		}
	}
	return false;
}

void GitAPI::UnifyDirectoryCaseInIndex()
{
	MTR_SCOPE("Git", __func__);

	// Lower case directory -> the case of its first entry in the index, both with trailing slash.
	std::unordered_map<std::string, std::string> chosenDirectories;
	// Each distinct directory is resolved once; files of the same directory are next to each other in the index.
	std::unordered_map<std::string, std::string> resolvedDirectories;
	struct RenamedEntry
	{
		git_index_entry entry;
		std::string path; // Owns the new path; entry.path points into it only right before the add.
	};
	std::vector<RenamedEntry> renamedEntries;

	const size_t count = git_index_entrycount(m_Index);
	for (size_t pos = 0; pos < count; pos++)
	{
		const git_index_entry* entry = git_index_get_byindex(m_Index, pos);
		const std::string path = entry->path;
		const size_t lastSlash = path.rfind('/');
		if (lastSlash == std::string::npos)
		{
			continue;
		}

		const std::string directory = path.substr(0, lastSlash + 1);
		auto resolved = resolvedDirectories.find(directory);
		if (resolved == resolvedDirectories.end())
		{
			std::string result = directory;
			for (size_t slash = directory.find('/'); slash != std::string::npos; slash = directory.find('/', slash + 1))
			{
				const std::string level = result.substr(0, slash + 1);
				const auto chosen = chosenDirectories.emplace(STDHelpers::ToLower(level), level).first;
				result.replace(0, slash + 1, chosen->second);
			}
			if (result != directory)
			{
				PRINT_VERBOSE("Directory case collision resolved: " << directory << " -> " << result);
			}
			resolved = resolvedDirectories.emplace(directory, result).first;
		}

		if (resolved->second != directory)
		{
			renamedEntries.push_back({ *entry, resolved->second + path.substr(lastSlash + 1) });
		}
	}

	// The index is case-insensitive, so adding the entry with the new case replaces the old one in place.
	for (RenamedEntry& renamed : renamedEntries)
	{
		renamed.entry.path = renamed.path.c_str();
		GIT2(git_index_add(m_Index, &renamed.entry));
	}
}

static std::tuple<int, std::string> runCommand(const std::string& command)
{
	std::string output;

	FILE* pipe = popen(command.c_str(), "r");
	if (!pipe)
		throw std::runtime_error(std::string("popen() failed: ") + strerror(errno));

	char buffer[256];
	while (fgets(buffer, sizeof(buffer), pipe) != nullptr)
		output += buffer;

	int exitCode = pclose(pipe);

	// pclose() returns a wait-status — extract the actual exit code
	if (WIFEXITED(exitCode))
		exitCode = WEXITSTATUS(exitCode);
	else
		exitCode = -1; // terminated abnormally (e.g. killed by signal)

	return { exitCode, output };
}

bool GitAPI::RepackWithSystemCommand(const std::string& repoPath, bool incrementalRepack)
{
	std::string command;
	command += "git -C \"";
	command += repoPath;
	command += "\" repack";
	if (!incrementalRepack)
	{
		command += " -a";
	}
	command += " -d"; // remove redundant packs after repack
	command += " -q"; // quiet mode, without process feedback
	command += " 2>&1";

	try
	{
		auto commandResult = runCommand(command);
		const auto& exitCode = std::get<0>(commandResult);
		if (exitCode != 0)
		{
			const auto& output = std::get<1>(commandResult);
			ERR("Git repack command failed with exit code: " << exitCode << std::endl
			                                                 << "output: " << output);
			return false;
		}
	}
	catch (const std::exception& e)
	{
		ERR("Git repack command failed: " << e.what());
		return false;
	}

	/* After repack, replace the ODB to release stale pack file handles.
	   git_odb_refresh() alone does NOT close FDs to deleted packs. */
	std::string objectsPath = std::string(git_repository_path(m_Repo)) + "objects";
	git_odb* freshOdb = nullptr;
	GIT2(git_odb_open(&freshOdb, objectsPath.c_str()));
	git_repository_set_odb(m_Repo, freshOdb);
	git_odb_free(freshOdb);

	return true;
}

std::string GitAPI::Commit(
    const std::string& depotPath,
    const std::string& cl,
    const std::string& user,
    const std::string& email,
    const int& timezone,
    std::string desc,
    const int64_t& timestamp,
    const std::string& mergeFromStream)
{
	MTR_SCOPE("Git", __func__);

	git_oid commitTreeID;
	GIT2(git_index_write_tree_to(&commitTreeID, m_Index, m_Repo));

	git_tree* commitTree = nullptr;
	GIT2(git_tree_lookup(&commitTree, m_Repo, &commitTreeID));

	git_signature* author = nullptr;
	GIT2(git_signature_new(&author, user.c_str(), email.c_str(), timestamp, timezone));

	STDHelpers::StripSurrounding(desc, '\n');
	STDHelpers::StripSurrounding(desc, '\r');
	STDHelpers::StripSurrounding(desc, ' ');
	STDHelpers::StripSurrounding(desc, '\t');

	std::string commitMsg = desc + "\n[p4-fusion: depot-paths = \"" + depotPath + "\": change = " + cl + "]";

	// Find the parent commits.
	// Order is very important.
	std::vector<std::string> parentRefs = { "HEAD" };
	if (!mergeFromStream.empty())
	{
		parentRefs.push_back("refs/heads/" + mergeFromStream);
	}

	git_commit* parents[2];
	int parentCount = 0;
	for (std::string& parentRef : parentRefs)
	{
		git_oid refOid;
		int errorCode = git_reference_name_to_id(&refOid, m_Repo, parentRef.c_str());
		if (errorCode != 0 && errorCode != GIT_ENOTFOUND)
		{
			GIT2(errorCode);
		}
		else if (errorCode != GIT_ENOTFOUND)
		{
			git_commit* refCommit = nullptr;
			GIT2(git_commit_lookup(&refCommit, m_Repo, &refOid));
			if (parentCount > 0)
			{
				commitMsg += "; merged from " + parentRef;
			}
			parents[parentCount++] = refCommit;
		}
		// Skip the reference if it wasn't found.  That means it doesn't
		// exist yet, which means there wasn't a previous commit for it.
		// Practically speaking, this should only happen in non-branching
		// mode on the first commit.
	}

	git_oid commitID;
	GIT2(git_commit_create(&commitID, m_Repo, "HEAD", author, author, "UTF-8", commitMsg.c_str(), commitTree, parentCount, (const git_commit**)parents));

	for (int i = 0; i < parentCount; i++)
	{
		git_commit_free(parents[i]);
		parents[i] = nullptr;
	}
	git_signature_free(author);
	git_tree_free(commitTree);

	return git_oid_tostr_s(&commitID);
}

void GitAPI::CloseIndex()
{
	GIT2(git_index_write(m_Index));
	git_index_free(m_Index);
}
