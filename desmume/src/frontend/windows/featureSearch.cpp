#include <windows.h>
#include <commctrl.h>
#include "featureSearch.h"
#include "resource.h"

#include <cwctype>
#include <sstream>
#include <string>
#include <vector>

namespace
{
	struct SearchEntry
	{
		std::wstring path;
		UINT commandId;
		bool enabled;
	};

	std::wstring CleanLabel(const std::wstring& label)
	{
		std::wstring result;
		for (size_t i = 0; i < label.size(); ++i)
		{
			if (label[i] == L'&')
			{
				if (i + 1 < label.size() && label[i + 1] == L'&')
					result += label[++i];
				continue;
			}
			result += (label[i] == L'\t') ? L' ' : label[i];
		}
		return result;
	}

	//Recursively collects menu item paths and adds them to a singular vector. Has to be clickable
	void CollectEntries(HMENU menu, const std::wstring& prefix, std::vector<SearchEntry>& out)
	{
		const int count = GetMenuItemCount(menu);
		for (int i = 0; i < count; ++i)
		{
			wchar_t text[256] = {};
			MENUITEMINFOW info = {};
			info.cbSize = sizeof(info);
			info.fMask = MIIM_FTYPE | MIIM_STRING | MIIM_ID | MIIM_STATE | MIIM_SUBMENU;
			info.dwTypeData = text;
			info.cch = 256;

			if (!GetMenuItemInfoW(menu, i, TRUE, &info) || (info.fType & MFT_SEPARATOR))
				continue;

			const std::wstring label = CleanLabel(text);
			const std::wstring path = prefix.empty() ? label : prefix + L" > " + label;

			if (info.hSubMenu)
				CollectEntries(info.hSubMenu, path, out);
			else if (info.wID != IDM_FEATURE_SEARCH)
				out.push_back({ path, info.wID, (info.fState & MFS_DISABLED) == 0 });
		}
	}

	std::wstring ToLower(std::wstring text)
	{
		for (wchar_t& c : text)
			c = static_cast<wchar_t>(std::towlower(c));
		return text;
	}

	//true if every word of the query appears somewhere in the path, in any order
	bool Matches(const std::wstring& path, const std::wstring& query)
	{
		const std::wstring haystack = ToLower(path);
		std::wistringstream words(ToLower(query));
		std::wstring word;
		while (words >> word)
		{
			if (haystack.find(word) == std::wstring::npos)
				return false;
		}
		return true;
	}

	void PopulateList(HWND dialog, const std::vector<SearchEntry>& entries)
	{
		wchar_t query[256] = {};
		GetDlgItemTextW(dialog, IDC_FEATURE_SEARCH_EDIT, query, 256);

		SendDlgItemMessageW(dialog, IDC_FEATURE_SEARCH_LIST, LB_RESETCONTENT, 0, 0);

		for (size_t i = 0; i < entries.size(); ++i)
		{
			const SearchEntry& entry = entries[i];
			if (!Matches(entry.path, query))
				continue;

			const std::wstring line = entry.enabled ? entry.path : entry.path + L" (unavailable)";
			const LRESULT row = SendDlgItemMessageW(dialog, IDC_FEATURE_SEARCH_LIST, LB_ADDSTRING, 0,
				reinterpret_cast<LPARAM>(line.c_str()));
			SendDlgItemMessageW(dialog, IDC_FEATURE_SEARCH_LIST, LB_SETITEMDATA, row,
				static_cast<LPARAM>(i));
		}

		// select the first match, so you can type and press Enter
		SendDlgItemMessageW(dialog, IDC_FEATURE_SEARCH_LIST, LB_SETCURSEL, 0, 0);
	}

	void RunSelection(HWND dialog)
	{
		const auto* entries = reinterpret_cast<const std::vector<SearchEntry>*>(
			GetWindowLongPtrW(dialog, DWLP_USER));
		const LRESULT row = SendDlgItemMessageW(dialog, IDC_FEATURE_SEARCH_LIST, LB_GETCURSEL, 0, 0);
		if (!entries || row == LB_ERR)
			return;

		const LRESULT index = SendDlgItemMessageW(dialog, IDC_FEATURE_SEARCH_LIST, LB_GETITEMDATA, row, 0);
		const SearchEntry& entry = (*entries)[index];

		if (!entry.enabled)
		{
			MessageBeep(MB_ICONWARNING);
			return;
		}
		EndDialog(dialog, entry.commandId);
	}

	//lets the arrow and page keys move through the results while typing
	LRESULT CALLBACK SearchEditProc(HWND edit, UINT message, WPARAM wParam, LPARAM lParam,
		UINT_PTR subclassId, DWORD_PTR)
	{
		if (message == WM_KEYDOWN &&
			(wParam == VK_UP || wParam == VK_DOWN || wParam == VK_PRIOR || wParam == VK_NEXT))
		{
			SendDlgItemMessageW(GetParent(edit), IDC_FEATURE_SEARCH_LIST, message, wParam, lParam);
			return 0;
		}
		if (message == WM_NCDESTROY)
			RemoveWindowSubclass(edit, SearchEditProc, subclassId);
		return DefSubclassProc(edit, message, wParam, lParam);
	}

	INT_PTR CALLBACK SearchDialogProc(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam)
	{
		switch (message)
		{
		case WM_INITDIALOG:
			// remember the list's address for later messages
			SetWindowLongPtrW(dialog, DWLP_USER, lParam);
			SetWindowSubclass(GetDlgItem(dialog, IDC_FEATURE_SEARCH_EDIT), SearchEditProc, 0, 0);
			PopulateList(dialog, *reinterpret_cast<const std::vector<SearchEntry>*>(lParam));
			return TRUE;

		case WM_COMMAND:
			if (LOWORD(wParam) == IDC_FEATURE_SEARCH_EDIT && HIWORD(wParam) == EN_CHANGE)
			{
				const auto* entries = reinterpret_cast<const std::vector<SearchEntry>*>(
					GetWindowLongPtrW(dialog, DWLP_USER));
				if (entries)
					PopulateList(dialog, *entries);
				return TRUE;
			}
			if (LOWORD(wParam) == IDOK ||
				(LOWORD(wParam) == IDC_FEATURE_SEARCH_LIST && HIWORD(wParam) == LBN_DBLCLK))
			{
				RunSelection(dialog);
				return TRUE;
			}
			if (LOWORD(wParam) == IDCANCEL)
			{
				EndDialog(dialog, 0);
				return TRUE;
			}
			break;
		}
		return FALSE;
	}
}

UINT ShowFeatureSearch(HINSTANCE instance, HWND owner, HMENU menu)
{
	std::vector<SearchEntry> entries;
	CollectEntries(menu, L"", entries);

	const INT_PTR result = DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_FEATURE_SEARCH), owner,
		SearchDialogProc, reinterpret_cast<LPARAM>(&entries));

	// 0 means closed without choosing; -1 means the dialog failed to open
	return result > 0 ? static_cast<UINT>(result) : 0;
}
