#pragma once

#include "GitUnrealCommon.h"
#include "GitUnrealLockClient.h"

#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

class FGitRepository;

/** What we know about one path's lock, from the last refresh plus our own lock/unlock calls since. */
struct FGitLockState
{
	bool bLocked = false;
	/** True when the current user holds the lock (from the server's verify reply, not from display names). */
	bool bOurs = false;
	FGitLfsLock Lock;
	/**
	 * True when the lock was found only by ignoring case (for example the lock is on "Foo.uasset" and we
	 * asked about "foo.uasset"). On Windows and Mac both names are the same file, so treat it as locked,
	 * but warn: tools that compare paths exactly will disagree.
	 */
	bool bCaseMismatch = false;
};

enum class EGitLockOpOutcome : uint8_t
{
	Succeeded,
	/** Lock: we already held it. Counts as success. */
	AlreadyOurs,
	/** Lock: someone else holds it. */
	LockedByOther,
	/** Unlock: there was no lock. Nothing to release. */
	NotLocked,
	/** Unlock: refused because the file has uncommitted changes (git-lfs refuses too). Use force to override. */
	RefusedModified,
	/** Unlock: the lock belongs to someone else and force was not given. */
	NotOurs,
	/**
	 * Unlock: refused because the file is changed in local commits that aren't pushed yet. Releasing the
	 * lock would let someone else change it before our version reaches the server. Use force to override.
	 */
	RefusedUnpushed,
	/** Network, authentication or server error. The lock state is unknown until the next refresh. */
	Failed,
};

struct FGitLockOpResult
{
	std::string Path;
	EGitLockOpOutcome Outcome = EGitLockOpOutcome::Failed;
	/** For LockedByOther and NotOurs: who holds it. */
	std::string OwnerName;
	std::string Message;

	bool Succeeded() const
	{
		return Outcome == EGitLockOpOutcome::Succeeded || Outcome == EGitLockOpOutcome::AlreadyOurs || Outcome == EGitLockOpOutcome::NotLocked;
	}
};

/**
 * Locks, unlocks and remembers locks for one repository.
 *
 * Read-only rules follow git-lfs: a file with the `lockable` attribute is writable while we hold its lock
 * and read-only otherwise. Other files are never touched. Thread-safe.
 */
class GITUNREALCORE_API FGitLockManager
{
public:
	FGitLockManager(std::shared_ptr<const FGitRepository> InRepository, std::shared_ptr<FGitLfsLockClient> InClient);

	/** Re-reads all locks from the server (POST /locks/verify) and replaces the cache. */
	bool Refresh(std::string& OutError);

	/** Cached state of one repository-relative path. Does not contact the server. */
	FGitLockState GetState(const std::string& RelativePath) const;

	/** All locks we hold, from the cache. */
	std::vector<FGitLfsLock> GetOurLocks() const;

	/** Every cached lock, ours and other people's. */
	std::vector<FGitLockState> GetAllLocks() const;

	/** Locks paths. On success, lockable files become writable. One result per path, in order. */
	std::vector<FGitLockOpResult> Lock(const std::vector<std::string>& RelativePaths);

	/**
	 * Unlocks paths. Refuses files with uncommitted changes, or changed in commits not yet pushed, unless
	 * bForce, because releasing the lock would let someone else edit a file whose latest version only we
	 * have. With bForce, other users' locks are released too. On success, lockable files without changes
	 * become read-only. One result per path.
	 */
	std::vector<FGitLockOpResult> Unlock(const std::vector<std::string>& RelativePaths, bool bForce = false);

	/**
	 * Gives back locks that Lock has just taken (Succeeded, not AlreadyOurs), when the checkout turns out to be
	 * refused. Skips Unlock's checks for local work: that work was there before the lock and never had its
	 * protection. Files without changes become read-only again. One result per path.
	 */
	std::vector<FGitLockOpResult> ReleaseJustTaken(const std::vector<std::string>& RelativePaths);

	/**
	 * Sets read-only flags after files changed on disk (sync, revert): lockable files we hold a lock on
	 * become writable, other lockable files read-only. Files without the `lockable` attribute are untouched.
	 */
	void ApplyReadOnlyFlags(const std::vector<std::string>& RelativePaths) const;

	/**
	 * Makes every lockable file we hold a lock on writable again. git-lfs's hooks (post-merge, post-commit,
	 * post-checkout) don't know our locks and make those files read-only, whoever ran git. NewFiles are files
	 * added but not committed yet: they need no lock, and become writable too unless someone else has locked
	 * the path. Never makes a file read-only. Does nothing while the cache holds another branch's locks.
	 */
	void RestoreWritable(const std::vector<std::string>& NewFiles = {}) const;

	/** True once Refresh has succeeded for the current branch. A server may keep separate locks per branch. */
	bool HasRefreshed() const;

	/** The branch changed since the last successful Refresh, so the cache holds another branch's locks. */
	bool IsForOtherBranch() const;

	FGitLfsLockClient& GetClient() const { return *Client; }

private:
	void SetCachedLock(const FGitLfsLock& Lock, bool bOurs);
	/** The ref locks are for now: the branch's, or on a detached HEAD the last one. Caller holds Mutex. */
	std::string CurrentRef() const;
	/** Tells the client which ref to send, and returns it. */
	std::string UpdateClientRef();
	/** Forgets a released lock, and remembers its id in ReleasedIds. */
	void RemoveCachedLock(const std::string& RelativePath, const std::string& LockId);
	void ApplyReadOnly(const std::vector<std::string>& RelativePaths, bool bReadOnly) const;

	std::shared_ptr<const FGitRepository> Repository;
	std::shared_ptr<FGitLfsLockClient> Client;

	/**
	 * Held while changing read-only flags. RestoreWritable can run while another thread unlocks: it checks the
	 * lock under this mutex, so it can't undo the read-only flag Unlock sets after forgetting the lock. Taken
	 * before Mutex, never after.
	 */
	mutable std::mutex FlagMutex;
	mutable std::mutex Mutex;
	/** Exact path (case-sensitive) -> lock. */
	std::map<std::string, FGitLockState> Locks;
	/** Lowercase path -> exact path, for case-insensitive lookups. */
	std::map<std::string, std::string> LowercaseIndex;
	/** Locks we released. A Refresh already under way then can still bring them back into the cache as ours. */
	std::set<std::string> ReleasedIds;
	bool bHasRefreshed = false;
	/** The ref the cache was read for. */
	std::string LocksRef;
};
