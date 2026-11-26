package android.accounts;

import android.content.Context;

/** Access to the embedded device's account registry, which starts with no authenticators. */
public final class AccountManager {
    /** @hide */
    public AccountManager() {}

    public static AccountManager get(Context context) {
        return (AccountManager) context.getSystemService(Context.ACCOUNT_SERVICE);
    }

    public Account[] getAccounts() { return new Account[0]; }
    public Account[] getAccountsByType(String type) { return getAccounts(); }

    public String getUserData(Account account, String key) {
        if (account == null || key == null) throw new IllegalArgumentException("Missing account or key");
        return null;
    }
}
