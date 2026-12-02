using System;
using System.Collections.Generic;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using Microsoft.Win32.SafeHandles;
using IsolatedStorageException = System.IO.IsolatedStorage.IsolatedStorageException;

namespace Nexia.Xna.IsolatedStorage;

internal static class IsoStore {
  private delegate uint RootFn(byte[] buffer, uint capacity, out ulong quota);

  private static readonly object Lock = new object();
  private static bool resolved;
  private static string root;
  private static long quota;

  internal static string Root(out long maxSize) {
    lock (Lock) {
      if (!resolved) {
        resolved = true;
        try {
          var handle = NativeLibrary.GetMainProgramHandle();
          if (NativeLibrary.TryGetExport(handle, "Nexia_XnaIsoStoreRoot",
                                         out IntPtr address)) {
            var fn = Marshal.GetDelegateForFunctionPointer<RootFn>(address);
            var buffer = new byte[1024];
            var length = fn(buffer, (uint)buffer.Length, out ulong bytes);
            if (length > 0 && length < buffer.Length) {
              root = Encoding.UTF8.GetString(buffer, 0, (int)length);
              quota = (long)Math.Min(bytes, (ulong)long.MaxValue);
            }
          }
        } catch (Exception e) {
          XnaOs.Log(XnaOs.Level.Error,
                    $"[xna] isostore: root lookup failed: {e.Message}");
        }
        if (root != null) {
          XnaOs.Log($"   isolated storage at {root} (quota {quota})");
        } else {
          XnaOs.Log(XnaOs.Level.Error, "[xna] isostore: no root available");
        }
      }
      maxSize = quota;
      return root;
    }
  }

  internal static IsolatedStorageException Fail(string operation, string path,
                                                Exception cause) {
    XnaOs.Log(XnaOs.Level.Error,
              $"[xna] isostore: {operation} {path} failed: " +
              $"{cause?.GetType().Name} {cause?.Message}");
    return new IsolatedStorageException(
        "An error occurred while accessing IsolatedStorage.", cause);
  }
}

public sealed class IsolatedStorageFile : IDisposable {
  private readonly string rootDir;
  private readonly long maxStorageSize;
  private bool disposed;
  private bool closed;
  private bool deleted;

  private IsolatedStorageFile(string root, long quota) {
    rootDir = root;
    maxStorageSize = quota;
  }

  public static IsolatedStorageFile GetUserStoreForApplication() {
    var root = IsoStore.Root(out long quota);
    if (root == null) {
      throw IsoStore.Fail("open", "store", null);
    }
    return new IsolatedStorageFile(root, quota);
  }

  public long Quota => maxStorageSize;

  public long AvailableFreeSpace {
    get {
      long used = 0;
      var files = new List<FileInfo>();
      Collect(new DirectoryInfo(rootDir).GetFileSystemInfos(), files);
      foreach (var file in files) {
        used += file.Length;
      }
      return maxStorageSize - used;
    }
  }

  private static void Collect(FileSystemInfo[] entries, List<FileInfo> files) {
    foreach (var entry in entries) {
      if (entry is DirectoryInfo directory) {
        Collect(directory.GetFileSystemInfos(), files);
      } else if (entry is FileInfo file) {
        files.Add(file);
      }
    }
  }

  public void Remove() {
    EnsureStoreIsValid();
    try {
      foreach (var entry in new DirectoryInfo(rootDir).GetFileSystemInfos()) {
        if (entry is DirectoryInfo directory) {
          directory.Delete(true);
        } else {
          entry.Delete();
        }
      }
    } catch (Exception e) {
      throw IsoStore.Fail("remove", rootDir, e);
    }
    deleted = true;
  }

  public bool IncreaseQuotaTo(long newQuotaSize) {
    if (newQuotaSize <= maxStorageSize) {
      throw new ArgumentException(
          "The new quota must be larger than the old quota.");
    }
    return false;
  }

  public void DeleteFile(string file) {
    if (file == null) {
      throw new ArgumentNullException(nameof(file));
    }
    EnsureStoreIsValid();
    var full = GetFullPath(file);
    try {
      new FileInfo(full).Delete();
    } catch (Exception e) {
      throw IsoStore.Fail("delete file", full, e);
    }
  }

  public bool FileExists(string path) {
    EnsureStoreIsValid();
    return File.Exists(GetFullPath(path));
  }

  public bool DirectoryExists(string path) {
    EnsureStoreIsValid();
    return Directory.Exists(GetFullPath(path));
  }

  public void CreateDirectory(string dir) {
    if (dir == null) {
      throw new ArgumentNullException(nameof(dir));
    }
    EnsureStoreIsValid();
    var full = GetFullPath(dir);
    var missing = DirectoriesToCreate(full);
    if (missing.Count == 0) {
      if (Directory.Exists(full)) {
        return;
      }
      throw IsoStore.Fail("create directory", full,
                          new IOException("a file has that name"));
    }
    try {
      Directory.CreateDirectory(missing[missing.Count - 1]);
    } catch (Exception e) {
      try {
        Directory.Delete(missing[0], true);
      } catch (Exception) {
      }
      throw IsoStore.Fail("create directory", full, e);
    }
  }

  private static List<string> DirectoriesToCreate(string full) {
    var missing = new List<string>();
    var length = full.Length;
    if (length >= 2 && (full[length - 1] == Path.DirectorySeparatorChar ||
                        full[length - 1] == Path.AltDirectorySeparatorChar)) {
      length--;
    }
    var at = Path.GetPathRoot(full)?.Length ?? 0;
    while (at < length) {
      at++;
      while (at < length && full[at] != Path.DirectorySeparatorChar &&
             full[at] != Path.AltDirectorySeparatorChar) {
        at++;
      }
      var prefix = full.Substring(0, at);
      if (!Directory.Exists(prefix)) {
        missing.Add(prefix);
      }
    }
    return missing;
  }

  public void DeleteDirectory(string dir) {
    if (dir == null) {
      throw new ArgumentNullException(nameof(dir));
    }
    EnsureStoreIsValid();
    var full = GetFullPath(dir);
    try {
      new DirectoryInfo(full).Delete(false);
    } catch (Exception e) {
      throw IsoStore.Fail("delete directory", full, e);
    }
  }

  public string[] GetFileNames() => GetFileNames("*");

  public string[] GetFileNames(string searchPattern) {
    if (searchPattern == null) {
      throw new ArgumentNullException(nameof(searchPattern));
    }
    EnsureStoreIsValid();
    return GetFileDirectoryNames(GetFullPath(searchPattern), true);
  }

  public string[] GetDirectoryNames() => GetDirectoryNames("*");

  public string[] GetDirectoryNames(string searchPattern) {
    if (searchPattern == null) {
      throw new ArgumentNullException(nameof(searchPattern));
    }
    EnsureStoreIsValid();
    return GetFileDirectoryNames(GetFullPath(searchPattern), false);
  }

  private static string[] GetFileDirectoryNames(string full, bool files) {
    var directory = Path.GetDirectoryName(full);
    var names = files ? Directory.GetFiles(directory, "*")
                      : Directory.GetDirectories(directory, "*");
    for (int i = 0; i < names.Length; i++) {
      names[i] = Path.GetFileName(names[i]);
    }
    return names;
  }

  public IsolatedStorageFileStream OpenFile(string path, FileMode mode) {
    EnsureStoreIsValid();
    return new IsolatedStorageFileStream(path, mode, this);
  }

  public IsolatedStorageFileStream OpenFile(string path, FileMode mode,
                                            FileAccess access) {
    EnsureStoreIsValid();
    return new IsolatedStorageFileStream(path, mode, access, this);
  }

  public IsolatedStorageFileStream OpenFile(string path, FileMode mode,
                                            FileAccess access,
                                            FileShare share) {
    EnsureStoreIsValid();
    return new IsolatedStorageFileStream(path, mode, access, share, this);
  }

  public IsolatedStorageFileStream CreateFile(string path) {
    EnsureStoreIsValid();
    return new IsolatedStorageFileStream(path, FileMode.Create,
                                         FileAccess.ReadWrite, FileShare.None,
                                         this);
  }

  public void Dispose() {
    Close();
    disposed = true;
  }

  private void Close() {
    if (!closed && !deleted) {
      closed = true;
      GC.SuppressFinalize(this);
    }
  }

  internal string GetFullPath(string partialPath) {
    if (Path.DirectorySeparatorChar != '\\') {
      partialPath = partialPath.Replace('\\', Path.DirectorySeparatorChar);
    }
    int start = 0;
    while (start < partialPath.Length &&
           (partialPath[start] == Path.DirectorySeparatorChar ||
            partialPath[start] == Path.AltDirectorySeparatorChar)) {
      start++;
    }
    var combined = Path.Combine(rootDir, partialPath.Substring(start));
    var resolved = Path.GetFullPath(combined);
    var rootFull = Path.GetFullPath(rootDir);
    if (!(resolved + Path.DirectorySeparatorChar)
             .StartsWith(rootFull, StringComparison.OrdinalIgnoreCase)) {
      throw IsoStore.Fail("resolve", partialPath,
                          new UnauthorizedAccessException("outside the store"));
    }
    return combined;
  }

  internal void EnsureStoreIsValid() {
    if (disposed) {
      throw new ObjectDisposedException(null,
                                        "The IsolatedStorageFile is disposed.");
    }
    if (deleted) {
      throw new IsolatedStorageException("The store has been removed.");
    }
    if (closed) {
      throw new InvalidOperationException("The store has been closed.");
    }
  }
}

public class IsolatedStorageFileStream : FileStream {
  private const int DefaultBufferSize = 128;

  private readonly string fullPath;

  public IsolatedStorageFileStream(string path, FileMode mode,
                                   IsolatedStorageFile isf)
      : this(path, mode,
             mode == FileMode.Append ? FileAccess.Write : FileAccess.ReadWrite,
             FileShare.None, isf) {}

  public IsolatedStorageFileStream(string path, FileMode mode,
                                   FileAccess access, IsolatedStorageFile isf)
      : this(path, mode, access,
             access == FileAccess.Read ? FileShare.Read : FileShare.None,
             isf) {}

  public IsolatedStorageFileStream(string path, FileMode mode,
                                   FileAccess access, FileShare share,
                                   IsolatedStorageFile isf)
      : base(Open(path, mode, access, share, isf), access, DefaultBufferSize) {
    fullPath = isf.GetFullPath(path);
    if (mode == FileMode.Append) {
      Seek(0, SeekOrigin.End);
    }
  }

  private static SafeFileHandle Open(string path, FileMode mode,
                                     FileAccess access, FileShare share,
                                     IsolatedStorageFile isf) {
    if (path == null) {
      throw new ArgumentNullException(nameof(path));
    }
    if (path.Length == 0 || path == "\\") {
      throw new ArgumentException("The path is not valid.");
    }
    if (isf == null) {
      throw new ArgumentNullException(nameof(isf));
    }
    isf.EnsureStoreIsValid();
    var full = isf.GetFullPath(path);
    try {
      return File.OpenHandle(full, mode, access, share);
    } catch (Exception e) {
      throw IsoStore.Fail("open", full, e);
    }
  }

  public override string Name => fullPath;
}
